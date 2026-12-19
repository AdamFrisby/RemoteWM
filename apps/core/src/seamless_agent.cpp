// Seamless-window agent wiring (ADR 0009).
//
// Reaching the agent, per session of an endpoint:
//   1. profile option `seamless_agent=tcp:<loopback port>` / `unix:<path>` (dev / test), or
//   2. the endpoint's companion when it granted the `seamless` scope: an authenticated tunnel
//      (Client::openTunnel(seamlessAgent)) whose local port the AgentClient connects to. A tunnel
//      is single-use, so a lost tunnel is re-opened with a bounded backoff while the session lives.
//   `seamless_agent=off` disables both.
//
// Windows: the agent's window events become RemoteWindow StateEvents tagged with the session.
//
// Per-window streams (PerWindowCapture): WindowRingSink backs every remote window with its own
// remotewm::frame ring (one ring per window generation). Core announces each as a surface with
// shm.window_id set and ties it to the window through RemoteWindow.surface_id; those surfaces
// only go to clients that subscribed with `window_surfaces`. The ring is a sealed memfd handed
// to the ring reader; it is a named ring only while the only interested clients cannot take
// descriptors. Streams are paused while nobody presents them and under the shield.
//
// Input: an InputEnvelope whose event names a window that has a live stream is injected by the
// agent (window-local coordinates / keysyms + the physical key), under the same gate as session
// input (focused session, ready, not shielded, not view-only). Everything else goes to the
// session's worker.
//
// Several controllers: an agent serves up to 4 controllers and ONE of them owns input. Core's
// role is `seamlessInputState` (owner | observer | unavailable + reason). While core is only an
// observer, window input is dropped (and the shell told, rate-limited) instead of being typed
// through the desktop session next to the owner's input. A full agent ("busy") is retried with
// backoff (by the AgentClient for direct agents, by a fresh tunnel through the companion).
// agent_client.h declares a member named `emit`; it must precede every Qt header.
#include <QCoreApplication>
#include <QPointer>
#include <atomic>
#include <mutex>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"
#include "remotewm/input/keymap.h"
#include "remotewm/seamless/agent_client.h"

namespace remotewm::core {

namespace cc = companion_client;
namespace {
const char* kLog = "core.seamless";

v1::RemoteWindow toProtoWindow(const seamless::TrackedWindow& t, const std::string& sessionKey) {
    const auto& w = t.window;
    v1::RemoteWindow out;
    out.set_window_id(w.id);
    out.set_session_id(sessionKey);
    out.set_title(w.title.substr(0, 512));
    out.set_app_id(w.appId.substr(0, 256));
    out.mutable_rect()->set_x(w.rect.x);
    out.mutable_rect()->set_y(w.rect.y);
    out.mutable_rect()->set_width(static_cast<std::uint32_t>(std::max(0, w.rect.w)));
    out.mutable_rect()->set_height(static_cast<std::uint32_t>(std::max(0, w.rect.h)));
    std::uint32_t flags = 0;
    if (w.state.mapped)
        flags |= v1::WINDOW_STATE_FLAG_VISIBLE;
    if (w.state.focused)
        flags |= v1::WINDOW_STATE_FLAG_FOCUSED;
    if (w.state.minimised)
        flags |= v1::WINDOW_STATE_FLAG_MINIMIZED;
    if (w.state.maximised)
        flags |= v1::WINDOW_STATE_FLAG_MAXIMIZED;
    if (w.state.fullscreen)
        flags |= v1::WINDOW_STATE_FLAG_FULLSCREEN;
    if (w.state.modal)
        flags |= v1::WINDOW_STATE_FLAG_MODAL;
    if (w.state.overrideRedirect || t.role != seamless::SurfaceRole::TopLevel)
        flags |= v1::WINDOW_STATE_FLAG_POPUP;
    if (w.frame.top > 0)
        flags |= v1::WINDOW_STATE_FLAG_DECORATED;
    out.set_state_flags(flags);
    out.set_z_order(0xffffffffu - w.stacking);  // proto: smaller = closer to the top
    out.set_parent_window_id(w.parent ? w.parent : t.attachedTo);
    out.set_pid(w.pid);
    if (w.volumePercent >= 0 && w.volumePercent <= 100) {
        out.set_volume_percent(static_cast<unsigned>(w.volumePercent));
        out.set_audio_muted(w.audioMuted);
    }
    // Protocol v3 metadata (ADR 0010); empty / zero from older agents. Remote-claimed: bounded again here.
    const auto dim = [](std::int32_t v) { return static_cast<std::uint32_t>(std::clamp(v, 0, 32767)); };
    out.set_wm_class(w.wmClass.substr(0, 128));
    out.set_wm_instance(w.wmInstance.substr(0, 128));
    out.set_role(w.role.substr(0, 128));
    out.set_transient_for(w.transientFor);
    out.set_modal(w.state.modal);
    out.set_urgent(w.state.urgent);
    out.set_min_width(dim(w.hints.min.w));
    out.set_min_height(dim(w.hints.min.h));
    out.set_max_width(dim(w.hints.max.w));
    out.set_max_height(dim(w.hints.max.h));
    out.set_inc_width(dim(w.hints.inc.w));
    out.set_inc_height(dim(w.hints.inc.h));
    out.set_base_width(dim(w.hints.base.w));
    out.set_base_height(dim(w.hints.base.h));
    out.set_icon_serial(w.iconSerial);
    out.set_desktop_file(w.desktopFile.substr(0, 255));
    out.set_maximised(w.state.maximised);
    out.set_fullscreen(w.state.fullscreen);
    out.set_focus_client_id(w.focusClient.substr(0, 64));
    return out;
}

seamless::StreamTier tierFor(v1::VisibilityTier t) {
    switch (t) {
        case v1::VISIBILITY_TIER_FOCUSED:
            return seamless::StreamTier::Interactive;
        case v1::VISIBILITY_TIER_VISIBLE:
            return seamless::StreamTier::Visible;
        case v1::VISIBILITY_TIER_THUMBNAIL:
            return seamless::StreamTier::Background;
        case v1::VISIBILITY_TIER_HIDDEN_PERSISTENT:
        case v1::VISIBILITY_TIER_SHIELDED:
        case v1::VISIBILITY_TIER_DISCONNECTED:
            return seamless::StreamTier::Paused;
        default:
            return seamless::StreamTier::Auto;
    }
}
// Update-rate order of the tiers (Auto = the agent's own choice, treated like Visible).
// Agent / connection text shown to the user: bounded, printable ASCII only.
std::string printable(const std::string& in, std::size_t max = 200) {
    std::string out;
    for (unsigned char ch : in.substr(0, max))
        if (ch >= 0x20 && ch < 0x7f)
            out.push_back(static_cast<char>(ch));
    return out;
}
// The frame channel was negotiated and not switched off after an error: the client's RegionCarved means "not
// verified yet" (AgentClient only reports PerWindowCapture after a decoded frame).
bool offersPerWindow(const seamless::SeamlessCapabilities& caps) {
    return caps.perWindowNegotiated;
}
bool isBusy(const Error& e) {
    return e.code == ErrorCode::Unavailable && e.message.find("(busy)") != std::string::npos;
}
constexpr qint64 kObserverNoticeIntervalMs = 10000;
constexpr int kPendingModeSettleMs = 4000;

int tierRank(seamless::StreamTier t) {
    switch (t) {
        case seamless::StreamTier::Paused:
            return 0;
        case seamless::StreamTier::Background:
            return 1;
        case seamless::StreamTier::Interactive:
            return 3;
        default:
            return 2;
    }
}
}  // namespace

// IWindowFrameSink on remotewm::frame rings. Every virtual is called on the AgentClient worker
// thread; the core loop only drains the event queue (and flips the atomics).
class WindowRingSink final : public seamless::IWindowFrameSink {
public:
    struct Event {
        enum class Kind { Created, Frame, Closed, Cursor } kind = Kind::Frame;
        seamless::RemoteWindowId window = 0;
        std::string surfaceId;
        // Created
        std::shared_ptr<vault::UniqueFd> fd;  // duplicate of the sealed memfd (null for a named ring)
        std::string name;
        std::uint32_t width = 0, height = 0, stride = 0, buffers = 0;
        std::uint64_t bytes = 0, generation = 0;
        bool alpha = false;
        // Frame
        std::uint64_t sequence = 0;
        bool full = false;
        std::vector<frame::Rect> rects;
        // Cursor
        std::shared_ptr<seamless::CursorImage> cursor;
    };

    WindowRingSink(SessionId session, std::function<void()> wake) : session_(session), wake_(std::move(wake)) {}

    // Core loop: named rings instead of memfds (no descriptor-capable client is interested).
    void setPreferNamed(bool named) { preferNamed_.store(named, std::memory_order_relaxed); }
    bool preferNamed() const { return preferNamed_.load(std::memory_order_relaxed); }

    std::vector<Event> drain() {
        std::lock_guard lock(mutex_);
        pending_.store(false, std::memory_order_relaxed);
        std::vector<Event> out;
        out.swap(queue_);
        return out;
    }

    seamless::WindowBuffer resize(seamless::RemoteWindowId window, std::uint32_t width, std::uint32_t height,
                                  std::uint32_t generation, const seamless::WindowFrameFormat& format) override {
        auto it = streams_.find(window);
        if (it == streams_.end()) {
            if (streams_.size() >= kMaxStreams)
                return {};  // window stays a crop of the desktop
            it = streams_.emplace(window, Stream{}).first;
            it->second.surfaceId = SurfaceId::generate().value.toBytes();
        }
        Stream& st = it->second;
        if (width == 0 || height == 0 || width > 16384 || height > 16384) {
            drop(window);
            return {};
        }
        const auto fmt = format.premultipliedAlpha ? frame::PixelFormat::Bgra8888 : frame::PixelFormat::Bgrx8888;
        // Names of core's own rings never collide with the worker's "<session>-<generation>".
        auto ring = preferNamed() ? frame::FrameRingWriter::create(
                                        frame::makeRingName(session_, (std::uint64_t{1} << 40) + ++nameSeq_), width,
                                        height, 3, fmt)
                                  : frame::FrameRingWriter::createMemfd(width, height, 3, fmt);
        if (!ring) {
            log::warn(kLog, "window_ring.create_failed", {{"reason", ring.error().message}});
            drop(window);
            return {};
        }
        st.writer.emplace(std::move(*ring));  // the previous generation's ring is released here
        st.rects.clear();
        st.full = true;
        Event e;
        e.kind = Event::Kind::Created;
        e.window = window;
        e.surfaceId = st.surfaceId;
        if (st.writer->isMemfd()) {
            auto dup = st.writer->dupFd();
            if (!dup) {
                drop(window);
                return {};
            }
            e.fd = std::make_shared<vault::UniqueFd>(*dup);
        } else {
            e.name = st.writer->name();
        }
        e.width = st.writer->width();
        e.height = st.writer->height();
        e.stride = st.writer->stride();
        e.buffers = st.writer->geometry().bufferCount;
        e.bytes = st.writer->geometry().totalSize;
        e.generation = generation;
        e.alpha = format.premultipliedAlpha;
        st.generation = generation;
        push(std::move(e), false);
        return buffer(st, frame::BeginMode::Discard);
    }

    seamless::WindowBuffer beginFrame(seamless::RemoteWindowId window) override {
        auto it = streams_.find(window);
        if (it == streams_.end() || !it->second.writer)
            return {};
        return buffer(it->second, frame::BeginMode::PreserveLatest);
    }

    void damage(seamless::RemoteWindowId window, const seamless::Rect& rect) override {
        auto it = streams_.find(window);
        if (it == streams_.end() || rect.empty() || rect.x < 0 || rect.y < 0)
            return;
        if (it->second.rects.size() >= 64)
            it->second.full = true;
        else
            it->second.rects.push_back(
                frame::Rect{static_cast<std::uint32_t>(rect.x), static_cast<std::uint32_t>(rect.y),
                            static_cast<std::uint32_t>(rect.w), static_cast<std::uint32_t>(rect.h)});
    }

    void frameComplete(seamless::RemoteWindowId window) override {
        auto it = streams_.find(window);
        if (it == streams_.end() || !it->second.writer)
            return;
        Stream& st = it->second;
        const bool full = st.full;
        if (!st.writer->publish(st.rects, full)) {
            st.rects.clear();
            return;
        }
        Event e;
        e.kind = Event::Kind::Frame;
        e.window = window;
        e.surfaceId = st.surfaceId;
        e.generation = st.generation;
        e.sequence = st.writer->publishedFrame();
        e.full = full;
        e.rects = std::move(st.rects);
        st.rects.clear();
        st.full = false;
        push(std::move(e), true);
    }

    void windowClosed(seamless::RemoteWindowId window) override { drop(window); }

    void cursorChanged(const seamless::CursorImage& cursor) override {
        if (cursor.width > 256 || cursor.height > 256 ||
            cursor.bgra.size() != std::size_t{cursor.width} * cursor.height * 4)
            return;
        Event e;
        e.kind = Event::Kind::Cursor;
        e.cursor = std::make_shared<seamless::CursorImage>(cursor);
        push(std::move(e), true);
    }

private:
    static constexpr std::size_t kMaxStreams = 256;
    struct Stream {
        std::optional<frame::FrameRingWriter> writer;
        std::string surfaceId;
        std::uint64_t generation = 0;
        std::vector<frame::Rect> rects;
        bool full = true;
    };

    seamless::WindowBuffer buffer(Stream& st, frame::BeginMode mode) {
        auto px = st.writer->beginFrame(mode);
        if (px.empty())
            return {};
        return seamless::WindowBuffer{px.data(), st.writer->stride(), px.size()};
    }

    void drop(seamless::RemoteWindowId window) {
        auto it = streams_.find(window);
        if (it == streams_.end())
            return;
        const bool announced = it->second.writer.has_value();
        Event e;
        e.kind = Event::Kind::Closed;
        e.window = window;
        e.surfaceId = it->second.surfaceId;
        streams_.erase(it);  // unlinks a named ring; a memfd lives on in whoever mapped it
        if (announced)
            push(std::move(e), false);
    }

    // `coalesce`: a newer Frame / Cursor event replaces a queued one of the same window (latest wins).
    void push(Event e, bool coalesce) {
        bool wake = false;
        {
            std::lock_guard lock(mutex_);
            bool replaced = false;
            if (coalesce)
                for (auto it = queue_.rbegin(); it != queue_.rend(); ++it) {
                    if (it->window != e.window && e.kind != Event::Kind::Cursor)
                        continue;
                    if (it->kind != e.kind) {
                        if (it->window == e.window)
                            break;  // keep the order relative to Created / Closed
                        continue;
                    }
                    if (e.kind == Event::Kind::Frame) {
                        e.full = e.full || it->full;
                        if (!e.full) {
                            e.rects.insert(e.rects.end(), it->rects.begin(), it->rects.end());
                            if (e.rects.size() > 64) {
                                e.rects.clear();
                                e.full = true;
                            }
                        } else {
                            e.rects.clear();
                        }
                    }
                    *it = std::move(e);
                    replaced = true;
                    break;
                }
            if (!replaced)
                queue_.push_back(std::move(e));
            wake = !pending_.exchange(true, std::memory_order_relaxed);
        }
        if (wake && wake_)
            wake_();
    }

    SessionId session_;
    std::function<void()> wake_;
    std::atomic<bool> preferNamed_{false};
    std::atomic<bool> pending_{false};
    std::mutex mutex_;
    std::vector<Event> queue_;
    std::map<seamless::RemoteWindowId, Stream> streams_;  // agent thread only
    std::uint64_t nameSeq_ = 0;
};

// ---------------------------------------------------------------- tier 1 without a desktop session (ADR 0011)
//
// An endpoint whose companion (remotewm-host on Windows / macOS, remotewm-companion + agent on Linux) granted
// `seamless` does not need an RDP/VNC session for Desktop mode: windows, pixels, input, catalogue and statistics all
// come through the companion's seamless tunnel. On client Windows an RDP login as the console user even takes over the
// console session that remotewm-host captures, so with a tier-1 host core does not open the RDP session unless asked:
//   profile option desktop_session = auto (default) | on | off
//     auto: RDP (and profiles without a protocol) -> agent only; VNC (a console viewer, steals nothing) -> as before
//     on:   always open the RDP/VNC session too (a warning is raised for RDP)
//     off:  agent only, whatever the protocol
//   session.connect desktop=true: this once, open the desktop session too (warning for RDP).
// A direct dev / test agent (seamless_agent=tcp:|unix:) always runs next to the session, as before.
bool Core::agentOnlyFor(const v1::Endpoint& e, const v1::ConnectionProfile& p, bool desktopRequested,
                        bool* warn) const {
    if (warn)
        *warn = false;
    const auto opt = [&](const char* k) {
        auto it = p.protocol_options().find(k);
        return it == p.protocol_options().end() ? std::string() : it->second;
    };
    const std::string direct = opt("seamless_agent");
    if (direct == "off" || !direct.empty())
        return false;
    const auto comp = companionForEndpoint(e.id());
    if (!comp || !companions_ || !comp->record.has(cc::Scope::SeamlessWindows))
        return false;
    const bool rdp =
        p.protocol() == v1::PROTOCOL_RDP || (p.protocol() == v1::PROTOCOL_FAKE && opt("mock.caps_protocol") == "rdp");
    const bool none = p.protocol() == v1::PROTOCOL_UNSPECIFIED;
    const std::string mode = opt("desktop_session");
    if (none || mode == "off")
        return true;
    if (mode == "on" || desktopRequested) {
        if (warn)
            *warn = rdp;
        return false;
    }
    return rdp;
}

void Core::beginAgentOnlyAttempt(SessionRt& s) {
    teardownWorker(s, false);
    stopAgent(s);
    s.seamlessMode = "pending";
    s.seamlessDetail = "opening the companion tunnel to the agent (no desktop session: tier-1 host)";
    s.seamlessInputState = "unavailable";
    s.seamlessInputReason = "agent not connected";
    s.agentViaCompanion = true;
    count("agent_only_attempts");
    log::info(kLog, "agent_only.attempt", {{"session", s.id.toString()}});
    openAgentTunnel(s);
}

// The agent-only transport failed or was lost: the ordinary reconnect policy decides what happens next
// (bounded backoff; a refusal that will not change ends OFFLINE with the reason).
void Core::agentOnlyDown(SessionRt& s, v1::ErrorCode code, const std::string& why, bool retryable) {
    stopAgent(s);
    s.seamlessMode = "unsupported";
    s.seamlessDetail = why;
    v1::Error err;
    err.set_code(code);
    err.set_message(why.substr(0, 300));
    onTransportDown(s, err, retryable, false);
}

// ---------------------------------------------------------------- start / stop

void Core::startAgent(SessionRt& s) {
    stopAgent(s);
    if (!s.projectionKey.empty())
        return;  // a projected output is not the session the agent reports on
    auto it = s.profile.protocol_options().find("seamless_agent");
    const std::string loc = it == s.profile.protocol_options().end() ? std::string() : it->second;
    s.seamlessMode = "unsupported";
    s.seamlessDetail =
        "no seamless agent (profile option seamless_agent, or a companion that granted the seamless scope)";
    s.seamlessInputState = "unavailable";
    s.seamlessInputReason = "no seamless agent";
    if (loc == "off") {
        s.seamlessDetail = "disabled by the connection profile";
        return;
    }
    if (!loc.empty()) {
        seamless::AgentEndpoint ep;
        if (loc.rfind("tcp:", 0) == 0) {
            const long port = std::strtol(loc.c_str() + 4, nullptr, 10);
            if (port <= 0 || port > 65535) {
                log::warn(kLog, "agent.bad_locator", {{"session", s.id.toString()}});
                s.seamlessDetail = "invalid seamless_agent locator";
                return;
            }
            ep = seamless::AgentEndpoint::tcp(static_cast<std::uint16_t>(port));
        } else if (loc.rfind("unix:", 0) == 0) {
            ep = seamless::AgentEndpoint::unixSocket(loc.substr(5));
        } else {
            log::warn(kLog, "agent.bad_locator", {{"session", s.id.toString()}});
            s.seamlessDetail = "invalid seamless_agent locator";
            return;
        }
        s.seamlessDetail = "connecting to the agent (direct)";
        s.seamlessInputReason = "agent not connected";
        launchAgent(s, ep, true);
        return;
    }
    const auto comp = companionForEndpoint(s.endpointKey);
    if (!comp || !companions_)
        return;
    if (!comp->record.has(cc::Scope::SeamlessWindows)) {
        s.seamlessDetail = "the endpoint's companion did not grant the seamless scope";
        return;
    }
    s.agentViaCompanion = true;
    s.seamlessDetail = "opening the companion tunnel to the agent";
    s.seamlessInputReason = "agent not connected";
    openAgentTunnel(s);
}

// Companion path: authorise + connect on the runner, then point an AgentClient at the tunnel.
void Core::openAgentTunnel(SessionRt& s) {
    const auto comp = companionForEndpoint(s.endpointKey);
    if (!comp || !companions_ || !comp->record.has(cc::Scope::SeamlessWindows))
        return;
    struct Job {
        cc::Client client;
        Result<std::unique_ptr<cc::Tunnel>> tunnel = fail(ErrorCode::Cancelled, "not run");
    };
    auto job = std::make_shared<Job>(Job{companionClient(*comp, options_.relayTimeoutMs)});
    const std::string key = s.key;
    const std::uint64_t epoch = ++s.agentEpoch;
    QPointer<Core> self(this);
    auto onClosed = [self, key, epoch](const cc::TunnelClosed& closed) {
        const std::string reason = cc::toString(closed.reason);
        QMetaObject::invokeMethod(
            qApp,
            [self, key, epoch, reason] {
                if (!self || self->stopped_)
                    return;
                if (auto* sp = self->sessionByKey(key); sp && sp->agentEpoch == epoch)
                    self->agentLost(*sp, "companion tunnel closed (" + reason + ")");
            },
            Qt::QueuedConnection);
    };
    auto st = runAsync(
        [job, onClosed] {
            cc::TunnelOptions to;
            to.acceptTimeout = std::chrono::seconds(15);
            to.onClosed = onClosed;
            job->tunnel = job->client.openTunnel(cc::TunnelTarget::seamlessAgent(), std::move(to));
        },
        [this, job, key, epoch] {
            auto* sp = sessionByKey(key);
            if (!sp || sp->agentEpoch != epoch)
                return;  // job (and its tunnel) just go away
            const auto sessionState = sp->sm.state();
            const bool attempting = sp->agentOnly && (sessionState == session::SessionState::Probing ||
                                                      sessionState == session::SessionState::Reconnecting ||
                                                      sessionState == session::SessionState::Authenticating ||
                                                      sessionState == session::SessionState::Connecting);
            if (!session::isConnected(sessionState) && !attempting)
                return;
            if (!job->tunnel) {
                count("seamless_tunnel_failures");
                const auto& e = job->tunnel.error();
                log::warn(kLog, "agent.tunnel_failed", {{"session", sp->id.toString()}, {"code", toString(e.code)}});
                if (sp->agentOnly) {  // the tunnel IS the session's transport
                    const bool final = e.code == ErrorCode::Unsupported || e.code == ErrorCode::PermissionDenied;
                    agentOnlyDown(*sp, final ? v1::ERROR_CODE_UNSUPPORTED : v1::ERROR_CODE_UNAVAILABLE,
                                  "companion: " + printable(e.message), !final);
                    return;
                }
                // Unsupported (no agent configured on the companion) and PermissionDenied do not
                // get better by retrying.
                if (e.code == ErrorCode::Unsupported || e.code == ErrorCode::PermissionDenied) {
                    sp->seamlessMode = "unsupported";
                    sp->seamlessDetail = "companion: " + e.message.substr(0, 200);
                    sp->seamlessInputState = "unavailable";
                    sp->seamlessInputReason = "no seamless agent";
                    publishSession(*sp);
                    publishEndpoint(sp->endpointKey);
                    return;
                }
                agentLost(*sp, "companion tunnel unavailable: " + e.message.substr(0, 200));
                return;
            }
            sp->agentTunnel = std::move(*job->tunnel);
            sp->seamlessDetail = "connecting to the agent through the companion";
            count("seamless_tunnels_opened");
            // A tunnel accepts exactly one connection and never reconnects: neither does the client.
            launchAgent(*sp, seamless::AgentEndpoint::tcp(sp->agentTunnel->localPort()), false);
        });
    if (!st)
        agentLost(s, "core is busy");
}

void Core::launchAgent(SessionRt& s, const seamless::AgentEndpoint& ep, bool reconnect) {
    const std::string key = s.key;
    QPointer<Core> self(this);
    auto sink = std::make_shared<WindowRingSink>(s.id, [self, key] {
        QMetaObject::invokeMethod(
            qApp,
            [self, key] {
                if (!self || self->stopped_)
                    return;
                if (auto* sp = self->sessionByKey(key))
                    self->pollAgent(*sp);
            },
            Qt::QueuedConnection);
    });
    sink->setPreferNamed(windowRingsNamed());
    seamless::AgentClientOptions opts;
    opts.reconnect = reconnect;
    // Protocol v3 (ADR 0010): identify this controller so that the agent can share input, presence and focus
    // ownership between clients. `seamless_protocol=2` in the profile keeps the v2 wire (one input owner).
    if (auto pv = s.profile.protocol_options().find("seamless_protocol");
        pv == s.profile.protocol_options().end() || pv->second != "2")
        opts.client = seamless::ClientIdentity{client_.id(), client_.name(), client_.color()};
    auto agent =
        std::make_shared<seamless::AgentClient>(ep, s.id, persist::idFromBytes<EndpointId>(s.endpointKey), opts);
    agent->setFrameSink(sink.get());
    if (auto st = agent->start(); !st) {
        log::warn(kLog, "agent.start_failed", {{"session", s.id.toString()}, {"reason", st.error().message}});
        s.seamlessDetail = "agent client did not start: " + st.error().message;
        s.agentTunnel.reset();
        return;
    }
    s.windowSink = std::move(sink);
    s.agent = std::move(agent);
    if (!s.agentTimer) {
        s.agentTimer = new QTimer(this);
        connect(s.agentTimer, &QTimer::timeout, this, [this, key] {
            if (auto* sp = sessionByKey(key))
                pollAgent(*sp);
        });
    }
    s.agentTimer->start(50);
    count("seamless_agents_started");
}

// The agent connection ended while the session is still live. Direct agents reconnect by
// themselves; the companion path opens a fresh tunnel after a bounded backoff.
void Core::agentLost(SessionRt& s, const std::string& why) {
    if (s.agentOnly) {  // no desktop session to fall back on: the session itself is down
        if (session::isConnected(s.sm.state()) || s.sm.state() == session::SessionState::Probing ||
            s.sm.state() == session::SessionState::Reconnecting ||
            s.sm.state() == session::SessionState::Authenticating || s.sm.state() == session::SessionState::Connecting)
            agentOnlyDown(s, v1::ERROR_CODE_UNAVAILABLE, why, true);
        return;
    }
    const bool viaCompanion = s.agentViaCompanion;
    const int attempt = s.agentRetry;
    stopAgent(s);
    s.seamlessMode = "unsupported";
    s.seamlessDetail = why;
    s.seamlessInputState = "unavailable";
    s.seamlessInputReason = why.find("(busy)") != std::string::npos ? "agent busy (controller limit reached); retrying"
                                                                    : "agent not connected";
    publishSession(s);
    publishEndpoint(s.endpointKey);
    if (!viaCompanion || !session::isConnected(s.sm.state()) || stopped_)
        return;
    s.agentViaCompanion = true;
    s.agentRetry = std::min(attempt + 1, 6);
    const std::string key = s.key;
    const std::uint64_t epoch = ++s.agentEpoch;
    QTimer::singleShot(std::min(30000, 1000 << std::min(attempt, 5)), this, [this, key, epoch] {
        auto* sp = sessionByKey(key);
        if (!sp || sp->agentEpoch != epoch || sp->agent || !session::isConnected(sp->sm.state()))
            return;
        openAgentTunnel(*sp);
    });
}

void Core::stopAgent(SessionRt& s) {
    if (s.agentTimer)
        s.agentTimer->stop();
    transfersSessionGone(s, true, {});  // agent transfers end with the agent connection
    ++s.agentEpoch;
    if (s.agent) {
        s.agent->stop();  // joins the worker thread: the sink is not called after this
        s.agent.reset();
    }
    s.windowSink.reset();  // releases every window ring (unlinks named ones)
    s.agentTunnel.reset();
    s.agentViaCompanion = false;
    s.agentRetry = 0;
    for (auto& [sid, ws] : s.windowSurfaces)
        announceSurface(ws.info, ws.fd.valid() ? ws.fd.get() : -1, true);
    s.windowSurfaces.clear();
    s.windowSurfaceIds.clear();
    s.windowTiers.clear();
    s.windowTiersApplied.clear();
    s.agentInputReqs.clear();
    s.desktopAudio.reset();
    s.desktopAllowed = 0;
    s.desktopReads.clear();
    s.pasteToken.clear();
    s.desktopSubscription = -1;
    s.desktopChannel = false;
    s.webLinks = false;
    s.microphoneSink = false;
    s.processPlayback = s.playbackPending = s.playbackFailed = false;
    s.processPlaybackOnly = false;
    s.playbackWindow = 0;
    s.agentKeysDown.clear();
    s.agentButtons = 0;
    s.agentPointerWindow = 0;
    s.agentWheelX = s.agentWheelY = 0;
    s.seamlessInput = false;
    s.seamlessInputState.clear();
    s.seamlessInputReason.clear();
    s.agentObserverNotifiedMs = 0;
    s.seamlessMode.clear();
    s.seamlessDetail.clear();
    s.agentOffersPerWindow = false;
    s.perWindowSettled = false;
    if (s.caps.seamless_windows())
        s.caps.set_seamless_windows(false);
    // The next agent connection starts from its own snapshot: windows of this one must not linger (an agent that
    // restarted, e.g. remotewm-wayland-agent, may have lost windows meanwhile or numbered them differently).
    for (const auto& [id, _] : s.windows) {
        v1::StateEvent out;
        out.mutable_window_removed()->set_session_id(s.key);
        out.mutable_window_removed()->set_window_id(id);
        broadcast(std::move(out));
    }
    s.windows.clear();
    s.windowIcons.clear();
    agentDesktopReset(s, "the seamless agent connection was closed");
}

// ---------------------------------------------------------------- events from the agent

// window_added / window_changed: clients that present window surfaces also learn which surface
// backs the window; everybody else sees it as a crop of the desktop surface, as before.
void Core::broadcastWindow(const SessionRt& s, const v1::RemoteWindow& w, bool isNew) {
    auto build = [&](bool withSurface) {
        v1::CoreToClient out;
        auto* ev = out.mutable_event();
        ev->set_sequence(++eventSeq_);
        ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
        auto* win =
            isNew ? ev->mutable_window_added()->mutable_window() : ev->mutable_window_changed()->mutable_window();
        *win = w;
        if (withSurface)
            if (auto it = s.windowSurfaceIds.find(w.window_id()); it != s.windowSurfaceIds.end())
                win->set_surface_id(it->second);
        return out;
    };
    std::optional<v1::CoreToClient> plain, rich;
    for (auto& [conn, c] : clients_) {
        if (!c.subscribed)
            continue;
        auto& msg = c.windowSurfaces ? rich : plain;
        if (!msg)
            msg = build(c.windowSurfaces);
        (void)conn->send(*msg);
    }
}

void Core::pollAgent(SessionRt& s) {
    if (!s.agent)
        return;
    bool lost = false;
    std::string lostWhy;
    syncDesktopChannel(s);
    for (const auto& ev : s.agent->drainEvents()) {
        if (const auto* packet = std::get_if<seamless::DesktopPacket>(&ev)) {
            onDesktopPacket(s, *packet);
            continue;
        }
        if (const auto* c = std::get_if<seamless::ConnectionChanged>(&ev)) {
            const bool up = c->state == seamless::AgentConnectionState::Connected;
            // An agent port that accepts and closes (agent not started yet, wrong service) cycles connecting ->
            // awaiting_hello -> backoff every few seconds for as long as it lasts: the first cycle and then every
            // 100th event at info, the rest at debug (soak finding: ~50k identical lines a day otherwise).
            s.agentStateEvents = up ? 0 : s.agentStateEvents + 1;
            const bool quiet = !up && s.agentStateEvents > 3 && s.agentStateEvents % 100 != 0;
            log::write(quiet ? log::Level::Debug : log::Level::Info, kLog, "agent.state",
                       {{"session", s.id.toString()},
                        {"state", seamless::toString(c->state)},
                        {"events_since_connected", s.agentStateEvents}});
            if (up)
                s.agentRetry = 0;
            if (up && s.agentOnly && !session::isConnected(s.sm.state())) {
                count("agent_only_connected");
                onTransportConnected(s);  // the agent connection is this session's transport
            }
            if (s.caps.seamless_windows() != up) {
                s.caps.set_seamless_windows(up);
                s.haveCaps = true;
                publishSession(s);
            }
            const bool down = c->state == seamless::AgentConnectionState::Stopped ||
                              c->state == seamless::AgentConnectionState::Backoff;
            if (down)
                agentDesktopReset(s, "the seamless agent connection was lost");
            if (down && isBusy(c->error)) {
                count("seamless_agent_busy");
                log::warn(
                    kLog, "agent.busy",
                    {{"session", s.id.toString()}, {"hint", "the agent serves 4 controllers; retrying with backoff"}});
            }
            // Through a tunnel the client does not reconnect: a dropped connection ends this attempt
            // (agentLost opens a fresh tunnel after a backoff).
            if (s.agentViaCompanion && down) {
                lost = true;
                lostWhy =
                    c->error.message.empty() ? "agent connection closed" : "agent: " + printable(c->error.message);
            } else if (down && c->state == seamless::AgentConnectionState::Backoff) {
                // Direct agent: the client keeps retrying with its own backoff (250 ms doubling to 5 s).
                const bool busy = isBusy(c->error);
                const std::string detail = (c->error.message.empty() ? std::string("agent connection closed")
                                                                     : "agent: " + printable(c->error.message)) +
                                           "; retrying";
                const std::string reason =
                    busy ? "agent busy (controller limit reached); retrying" : "agent not connected";
                if (s.seamlessMode != "unsupported" || s.seamlessDetail != detail ||
                    s.seamlessInputState != "unavailable" || s.seamlessInputReason != reason) {
                    s.seamlessMode = "unsupported";
                    s.seamlessDetail = detail;
                    s.seamlessInput = false;
                    s.seamlessInputState = "unavailable";
                    s.seamlessInputReason = reason;
                    publishSession(s);
                    publishEndpoint(s.endpointKey);
                }
            }
        } else if (const auto* cap = std::get_if<seamless::CapabilitiesChanged>(&ev)) {
            const auto& caps = cap->capabilities;
            // "Not connected" capabilities: the ConnectionChanged that follows says why (busy, refused, ...).
            if (caps.mode == seamless::SeamlessMode::Unsupported && caps.agent.empty()) {
                if (s.seamlessInput || s.seamlessInputState != "unavailable") {
                    s.agentKeysDown.clear();  // the agent released everything this connection held
                    s.agentButtons = 0;
                    s.seamlessMode = "unsupported";
                    s.seamlessDetail = "agent not connected";
                    s.seamlessInput = false;
                    s.seamlessInputState = "unavailable";
                    s.seamlessInputReason = "agent not connected";
                    publishSession(s);
                    publishEndpoint(s.endpointKey);
                }
                continue;
            }
            // An agent that offers per-window capture is reported RegionCarved by the client until a first frame
            // was decoded. While the session has no window yet (nothing could have been streamed) that is not
            // known: "pending", settled by the first frame or, failing that, shortly after the first window.
            s.agentOffersPerWindow = caps.mode == seamless::SeamlessMode::RegionCarved && offersPerWindow(caps);
            std::string mode = seamless::toString(caps.mode);
            if (caps.mode == seamless::SeamlessMode::PerWindowCapture)
                s.perWindowSettled = true;
            if (s.agentOffersPerWindow && !s.perWindowSettled)
                mode = "pending";
            const std::string detail = (caps.agent.empty() ? std::string("agent") : printable(caps.agent, 64)) + " (" +
                                       seamless::toString(caps.provenance) +
                                       (s.agentViaCompanion ? ", via companion)" : ", direct)") +
                                       (s.agentOnly ? "; no desktop session (tier-1 host)" : "");
            const bool input = caps.mode == seamless::SeamlessMode::PerWindowCapture && caps.inputInjection;
            // Core's role among the agent's controllers. The client states why input is off in
            // caps.limits ("Input injection ..."); an agent that never offered input says nothing.
            // Protocol v3 with multi-client input: there is no owner / observer, every controller that
            // negotiated input injects ("shared"). The v2 roles below only exist on older agents (or
            // with seamless_protocol=2).
            const bool v3Changed = s.agentProtocol != caps.protocolVersion || s.agentMultiInput != caps.multiInput ||
                                   s.agentApps != caps.apps || s.agentStats != caps.stats ||
                                   s.agentIcons != caps.icons || s.agentPresence != caps.presence ||
                                   s.agentWindowStates != caps.windowStates || s.agentAppAudio != caps.appAudio;
            s.agentProtocol = caps.protocolVersion;
            s.agentMultiInput = caps.multiInput;
            s.agentApps = caps.apps;
            s.agentStats = caps.stats;
            s.agentIcons = caps.icons;
            s.agentPresence = caps.presence;
            s.agentWindowStates = caps.windowStates;
            s.agentAppAudio = caps.appAudio;
            const bool channel = caps.desktopChannel && (s.agentOnly || s.streamActive);
            s.webLinks = channel && caps.webLinks;
            s.microphoneSink = channel && caps.microphoneSink;
            s.processPlayback = channel && caps.processPlayback;
            s.processPlaybackOnly = s.processPlayback && caps.processPlaybackOnly;
            if (s.desktopChannel != channel) {
                s.desktopChannel = channel;
                s.audioSent.clear();
                if (s.audioRegistered)
                    audioSessionUp(s);
            }
            syncDesktopChannel(s);
            std::string state = caps.multiInput ? "shared" : "owner", reason;
            if (caps.multiInput && caps.inputInjection)
                reason = "every attached controller may inject (protocol v3)";
            if (!caps.inputInjection) {
                std::string note;
                for (const auto& l : caps.limits)
                    if (l.rfind("Input injection", 0) == 0)
                        note = printable(l);
                const bool observer =
                    note.find("another controller") != std::string::npos || note.find("withdrawn") != std::string::npos;
                state = observer ? "observer" : "unavailable";
                reason = observer ? "another controller owns input on this agent; core takes over when it disconnects"
                         : note.empty() ? "the agent does not offer input injection"
                                        : note;
            }
            const std::string was = s.seamlessInputState;
            if (v3Changed || mode != s.seamlessMode || detail != s.seamlessDetail || input != s.seamlessInput ||
                state != was || reason != s.seamlessInputReason) {
                if (state != "owner" &&
                    state != "shared") {  // nothing core pressed can stay down on our side of the books
                    s.agentKeysDown.clear();
                    s.agentButtons = 0;
                }
                s.seamlessMode = mode;
                s.seamlessDetail = detail;
                s.seamlessInput = input;
                s.seamlessInputState = state;
                s.seamlessInputReason = reason;
                log::info(kLog, "agent.capabilities",
                          {{"session", s.id.toString()}, {"mode", mode}, {"input", input}, {"input_state", state}});
                if (state != was) {
                    count("seamless_input_" + state);  // seamless_input_owner / _observer / _unavailable transitions
                    if (was == "observer" && state == "owner") {
                        s.agentObserverNotifiedMs = 0;
                        notify("info",
                               "Window input is available again: this controller now owns input on the endpoint's "
                               "seamless agent",
                               s.endpointKey);
                    }
                }
                publishSession(s);
                publishEndpoint(s.endpointKey);
                if (v3Changed) {
                    s.statsIntervalSent = 0;
                    updateStatsDemand();
                    publishHostStats(s);
                }
            }
        } else if (const auto* w = std::get_if<seamless::WindowEvent>(&ev)) {
            const std::uint64_t id = w->tracked.window.id;
            if (w->kind == seamless::WindowEvent::Kind::Removed) {
                s.windowTiers.erase(id);
                s.windowTiersApplied.erase(id);
                s.windowIcons.erase(id);
                if (s.windows.erase(id) == 0)
                    continue;
                v1::StateEvent out;
                out.mutable_window_removed()->set_session_id(s.key);
                out.mutable_window_removed()->set_window_id(id);
                broadcast(std::move(out));
            } else {
                if (s.windows.size() >= 1024 && !s.windows.count(id))
                    continue;
                const bool isNew = !s.windows.count(id);
                if (isNew && s.windows.empty() && !s.perWindowSettled) {
                    // First window: give its first frame a moment, then report what is true (region carving when
                    // no frame came).
                    const std::string key = s.key;
                    const std::uint64_t epoch = s.agentEpoch;
                    QTimer::singleShot(kPendingModeSettleMs, this, [this, key, epoch] {
                        auto* sp = sessionByKey(key);
                        if (!sp || sp->agentEpoch != epoch || sp->perWindowSettled)
                            return;
                        sp->perWindowSettled = true;
                        if (sp->seamlessMode == "pending") {
                            sp->seamlessMode = "region_carved";
                            publishSession(*sp);
                            publishEndpoint(sp->endpointKey);
                        }
                    });
                }
                auto pw = toProtoWindow(w->tracked, s.key);
                pw.set_from_snapshot(isNew ? w->fromSnapshot : s.windows.at(id).from_snapshot());
                pw.set_meta_v3(s.agentProtocol >= 3);
                stampWindow(s, &pw);
                s.windows[id] = pw;
                if (isNew)
                    applyWindowTier(s, id);
                broadcastWindow(s, pw, isNew);
            }
            count("seamless_window_events");
        } else if (agentTransferEvent(s, &ev)) {
            // file transfers, drops, drag-out (transfers.cpp)
        } else if (agentDesktopEvent(s, &ev)) {
            // presence / focus owner / icon / app catalogue / host statistics (desktop.cpp)
        } else if (const auto* done = std::get_if<seamless::RequestCompleted>(&ev)) {
            if (s.agentPending.count(done->result.req)) {
                agentRequestCompleted(s, done->result.req, done->result.ok, done->result.error);
                continue;
            }
            if (s.agentInputReqs.erase(done->result.req) == 0)
                continue;
            count(done->result.ok ? "seamless_input_acked" : "seamless_input_rejected");
            if (!done->result.ok) {  // agent-supplied text: bounded, printable only; never the key itself
                std::string why;
                for (unsigned char ch : done->result.error.substr(0, 120))
                    if (ch >= 0x20 && ch != 0x7f)
                        why.push_back(static_cast<char>(ch));
                const auto now = uptime_.elapsed();
                if (now - s.lastInputNotice >= 3000 && !shieldActive()) {
                    s.lastInputNotice = now;
                    const char* help =
                        why == "occluded"
                            ? "A window on the Host is covering this point. Bring the app forward or check its dialogs."
                        : why == "elevated_window" ? "Windows requires elevated input. Check the app on the Host."
                        : why == "focus_failed" ? "The Host could not focus this window. Select it again before typing."
                                                : "The Host rejected input. Check the active window and sign-in state.";
                    notify("warning", help, s.endpointKey);
                }
                log::warn(kLog, "agent.input_rejected", {{"session", s.id.toString()}, {"reason", why}});
            }
        }
    }
    if (s.windowSink) {
        for (auto& e : s.windowSink->drain()) {
            using K = WindowRingSink::Event::Kind;
            switch (e.kind) {
                case K::Created: {
                    v1::SurfaceInfo info;
                    info.set_surface_id(e.surfaceId);
                    info.set_session_id(s.key);
                    info.set_scale_percent(100);
                    auto* shm = info.mutable_shm();
                    shm->set_surface_id(e.surfaceId);
                    shm->set_shm_name(e.name);
                    shm->set_width(e.width);
                    shm->set_height(e.height);
                    shm->set_stride(e.stride);
                    shm->set_pixel_format(e.alpha ? v1::PIXEL_FORMAT_BGRA8888 : v1::PIXEL_FORMAT_BGRX8888);
                    shm->set_buffer_count(e.buffers);
                    shm->set_shm_size_bytes(e.bytes);
                    shm->set_generation(e.generation);
                    shm->set_window_id(e.window);
                    auto& ws = s.windowSurfaces[e.surfaceId];
                    ws.info = info;
                    ws.fd = e.fd ? vault::UniqueFd(e.fd->release())
                                 : vault::UniqueFd();  // replaces the previous generation
                    const bool firstForWindow = !s.windowSurfaceIds.count(e.window);
                    s.windowSurfaceIds[e.window] = e.surfaceId;
                    announceSurface(info, ws.fd.valid() ? ws.fd.get() : -1);
                    count("seamless_window_surfaces");
                    if (firstForWindow)
                        if (auto wit = s.windows.find(e.window); wit != s.windows.end())
                            broadcastWindow(s, wit->second, false);
                    break;
                }
                case K::Frame: {
                    auto it = s.windowSurfaces.find(e.surfaceId);
                    if (it == s.windowSurfaces.end() || it->second.info.shm().generation() != e.generation)
                        break;
                    it->second.info.set_last_frame_sequence(e.sequence);
                    count("seamless_window_frames");
                    if (s.agentOnly) {  // no desktop surface: the windows' frames are the session's freshness (§10.3)
                        const bool first = s.lastFrameMs < 0;
                        noteFrame(s);
                        if (first)
                            publishSession(s);
                    }
                    v1::CoreToClient out;
                    auto* ev = out.mutable_event();
                    ev->set_sequence(++eventSeq_);
                    ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
                    ev->mutable_frame_ready()->set_session_id(s.key);
                    auto* f = ev->mutable_frame_ready()->mutable_frame();
                    f->set_surface_id(e.surfaceId);
                    f->set_frame_sequence(e.sequence);
                    f->set_full(e.full);
                    f->set_generation(e.generation);
                    f->set_capture_time_ns(frame::monotonicNowNs());
                    for (const auto& r : e.rects) {
                        auto* d = f->add_dirty_rects();
                        d->set_x(static_cast<std::int32_t>(r.x));
                        d->set_y(static_cast<std::int32_t>(r.y));
                        d->set_width(r.width);
                        d->set_height(r.height);
                    }
                    for (auto& [conn, c] : clients_)
                        if (c.subscribed && c.frames && c.windowSurfaces)
                            (void)conn->send(out);
                    break;
                }
                case K::Closed: {
                    auto it = s.windowSurfaces.find(e.surfaceId);
                    if (it == s.windowSurfaces.end())
                        break;
                    announceSurface(it->second.info, it->second.fd.valid() ? it->second.fd.get() : -1, true);
                    s.windowSurfaces.erase(it);
                    if (auto wit = s.windowSurfaceIds.find(e.window);
                        wit != s.windowSurfaceIds.end() && wit->second == e.surfaceId) {
                        s.windowSurfaceIds.erase(wit);
                        if (auto w = s.windows.find(e.window); w != s.windows.end())
                            broadcastWindow(s, w->second, false);  // back to a desktop crop
                    }
                    break;
                }
                case K::Cursor: {
                    if (!e.cursor)
                        break;
                    // Session-wide cursor of the per-window streams (surface_id empty).
                    v1::CoreToClient out;
                    auto* ev = out.mutable_event();
                    ev->set_sequence(++eventSeq_);
                    ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
                    ev->mutable_cursor_changed()->set_session_id(s.key);
                    auto* shape = ev->mutable_cursor_changed()->mutable_cursor()->mutable_shape();
                    shape->set_width(e.cursor->width);
                    shape->set_height(e.cursor->height);
                    shape->set_hotspot_x(e.cursor->hotX);
                    shape->set_hotspot_y(e.cursor->hotY);
                    shape->set_bgra(e.cursor->bgra.data(), e.cursor->bgra.size());
                    count("seamless_cursor_changes");
                    for (auto& [conn, c] : clients_)
                        if (c.subscribed && c.frames && c.windowSurfaces)
                            (void)conn->send(out);
                    break;
                }
            }
        }
    }
    if (lost)
        agentLost(s, lostWhy);
}

// ---------------------------------------------------------------- stream demand and tiers

// Named rings only while clients that present window surfaces exist but none can take descriptors.
bool Core::windowRingsNamed() const {
    bool wanted = false;
    for (const auto& [conn, c] : clients_) {
        if (!c.subscribed || !c.windowSurfaces)
            continue;
        if (c.fdRings)
            return false;
        wanted = true;
    }
    return wanted;
}

bool Core::applyWindowTier(SessionRt& s, std::uint64_t windowId) {
    if (!s.agent)
        return false;
    bool demand = false;
    for (const auto& [conn, c] : clients_)
        demand = demand || (c.subscribed && c.windowSurfaces);
    auto tier = seamless::StreamTier::Paused;  // nobody presents window surfaces, or the shield is up
    if (demand && !shieldActive()) {
        auto it = s.windowTiers.find(windowId);
        tier = tierFor(it == s.windowTiers.end() ? v1::VISIBILITY_TIER_UNSPECIFIED : it->second);
    }
    const auto sent = s.agent->setStreamTier(windowId, tier);  // Unsupported until the frame channel is negotiated
    if (!sent)
        return false;
    // A raised tier (paused -> shown, background -> visible, ...) must show current pixels at once:
    // ask for a keyframe. Newer agents send one on a tier raise themselves; asking again is
    // harmless and keeps core correct against older agents.
    auto prev = s.windowTiersApplied.find(windowId);
    const int before =
        prev == s.windowTiersApplied.end() ? -1 : tierRank(static_cast<seamless::StreamTier>(prev->second));
    s.windowTiersApplied[windowId] = static_cast<int>(tier);
    if (before >= 0 && tierRank(tier) > before && s.agent->requestKeyframe(windowId)) {
        count("seamless_keyframes_requested");
        return true;
    }
    return false;
}

// Subscriptions or the shield changed: re-derive every window's stream tier; when the kind of
// ring the clients can open changed, restart the stream set so every window gets a fresh ring.
//
// newPresenter: a client was just handed the existing window rings (it subscribed with
// window_surfaces, or it became the ring reader). A ring only holds what was painted since it
// was created, and a reader that maps it late may find the frame it needs already recycled, so
// every streaming window whose tier did NOT change (a change asks by itself, above) is requested
// in full: AgentClient::requestKeyframe, "the sink's consumer changed while the tier stayed".
void Core::updateWindowStreamDemand(bool newPresenter) {
    if (stopped_)
        return;
    const bool named = windowRingsNamed();
    for (auto& [k, s] : sessions_) {
        if (!s->agent || !s->windowSink)
            continue;
        if (s->windowSink->preferNamed() != named && !s->windowSurfaces.empty() &&
            session::isConnected(s->sm.state())) {
            log::info(kLog, "agent.restart_for_ring_kind", {{"session", s->id.toString()}, {"named", named}});
            startAgent(*s);
            continue;
        }
        s->windowSink->setPreferNamed(named);
        for (const auto& [id, w] : s->windows) {
            if (applyWindowTier(*s, id) || !newPresenter || !s->windowSurfaceIds.count(id))
                continue;
            auto applied = s->windowTiersApplied.find(id);
            if (applied == s->windowTiersApplied.end() ||
                static_cast<seamless::StreamTier>(applied->second) == seamless::StreamTier::Paused)
                continue;
            if (s->agent->requestKeyframe(id)) {
                count("seamless_keyframes_requested");
                count("seamless_keyframes_for_new_presenter");
            }
        }
    }
}

Status Core::reportWindowVisibility(const v1::ReportWindowVisibility& r) {
    auto* s = sessionByKey(r.session_id());
    if (!s || !s->windows.count(r.window_id()))
        return fail(ErrorCode::NotFound, "no such remote window");
    if (r.visibility() > v1::VISIBILITY_TIER_HIDDEN_PERSISTENT)
        return fail(ErrorCode::InvalidArgument, "invalid visibility tier");
    if (!s->agent)
        return fail(ErrorCode::Unsupported, "this session has no per-window streams");
    s->windowTiers[r.window_id()] = r.visibility();
    applyWindowTier(*s, r.window_id());
    return {};
}

// ---------------------------------------------------------------- input

// True when the event was consumed by the agent path (injected, or dropped by its gate).
bool Core::routeWindowInput(SessionRt& s, const v1::InputEnvelope& input) {
    const std::uint64_t window = input.has_keyboard()  ? input.keyboard().window_id()
                                 : input.has_pointer() ? input.pointer().window_id()
                                                       : 0;
    if (window == 0 || !s.agent || !s.windowSurfaceIds.count(window))
        return false;  // session path
    // ADR 0014: while the endpoint shows its lock / sign-in screen or another secure desktop, the user's agent cannot
    // inject anything there; only the host service's stream reaches it. Everything goes to the session (the stream).
    if (s.streamActive && !s.remoteConsole.empty() && s.remoteConsole != "user") {
        count("seamless_input_to_secure_desktop");
        return false;
    }
    if (s.seamlessInputState == "observer") {
        // Another controller owns this desktop's pointer and keyboard. Typing through the desktop
        // session instead would interleave with its input (stuck modifiers, broken drags): drop,
        // and say so - once per interval, never per key.
        ++s.inputDropped;
        count("input_dropped");
        count("seamless_input_dropped_observer");
        const qint64 now = uptime_.elapsed();
        if (inputEligible(s) &&
            (s.agentObserverNotifiedMs == 0 || now - s.agentObserverNotifiedMs >= kObserverNoticeIntervalMs)) {
            s.agentObserverNotifiedMs = std::max<qint64>(1, now);
            count("seamless_input_observer_notices");
            notify("warning",
                   "Window input dropped: another controller owns input on this endpoint's seamless agent (this "
                   "controller is an observer "
                   "until that one disconnects)",
                   s.endpointKey);
        }
        return true;
    }
    if (!s.seamlessInput)
        return false;  // no injection on this agent: session path, as before
    if (!inputEligible(s)) {
        ++s.inputDropped;
        count("input_dropped");
        return true;
    }
    if (input.has_keyboard() && input.keyboard().pressed())
        s.pasteToken.clear();
    if (input.has_pointer() && input.pointer().buttons())
        s.pasteToken.clear();
    bool sent = false;
    auto track = [&](const Result<std::uint64_t>& r) {
        if (!r) {
            count("seamless_input_send_failures");
            return;
        }
        sent = true;
        if (*r != 0 && s.agentInputReqs.size() < 1024)
            s.agentInputReqs.insert(*r);
    };
    if (input.has_keyboard()) {
        const auto& k = input.keyboard();
        std::uint32_t keysym = k.keysym();
        if (keysym == 0 && k.unicode_scalar() != 0)
            keysym = k.unicode_scalar() < 0x100 ? k.unicode_scalar() : 0x01000000u + k.unicode_scalar();
        if (keysym == 0) {  // the agent injects keysyms only
            ++s.inputDropped;
            count("input_dropped");
            return true;
        }
        // Physical key: the shell's HID usage as an X keycode (evdev + 8), else the controller's own
        // keycode. The agent injects by keycode when its layout has this keysym on that key and by
        // keysym otherwise, and pairs the release with the press through it.
        std::uint32_t code = 0;
        if (k.physical_usage() != 0)
            code = remotewm::input::usageToXkbKeycode(k.physical_usage()).value_or(0);
        if (code == 0 && k.platform_scancode() >= 8 && k.platform_scancode() <= 255)
            code = k.platform_scancode();
        if (code > 255)
            code = 0;
        // ModifierMask and seamless::KeyModifier agree on Shift / Control / Alt / Super.
        const std::uint32_t mods = k.active_modifiers() & (seamless::kModShift | seamless::kModControl |
                                                           seamless::kModAlt | seamless::kModSuper);
        const std::uint64_t identity = code != 0 ? (std::uint64_t{1} << 32) | code : keysym;
        if (k.pressed()) {
            if (s.agentKeysDown.size() < 256 || s.agentKeysDown.count(identity))
                s.agentKeysDown[identity] = SessionRt::AgentHeldKey{window, keysym, code};
        } else {
            s.agentKeysDown.erase(identity);
        }
        track(s.agent->sendKey(window, seamless::KeyInput{keysym, k.pressed(), k.pressed() ? mods : 0, code}));
    } else {
        const auto& p = input.pointer();
        if (p.relative()) {  // window-local absolute coordinates only
            ++s.inputDropped;
            count("input_dropped");
            return true;
        }
        seamless::PointerInput in;
        in.x = p.x();
        in.y = p.y();
        if (s.agentPointerWindow != window && s.agentButtons != 0)
            agentReleaseInput(s);  // never drag across windows
        s.agentPointerWindow = window;
        s.agentPointerX = p.x();
        s.agentPointerY = p.y();
        in.action = seamless::PointerInput::Action::Move;
        track(s.agent->sendPointer(window, in));
        static constexpr std::pair<std::uint32_t, std::uint8_t> kButtons[] = {{v1::POINTER_BUTTON_MASK_LEFT, 1},
                                                                              {v1::POINTER_BUTTON_MASK_MIDDLE, 2},
                                                                              {v1::POINTER_BUTTON_MASK_RIGHT, 3},
                                                                              {v1::POINTER_BUTTON_MASK_BACK, 8},
                                                                              {v1::POINTER_BUTTON_MASK_FORWARD, 9}};
        for (const auto& [mask, button] : kButtons) {
            const bool was = s.agentButtons & mask, now = p.buttons() & mask;
            if (was == now)
                continue;
            in.action = now ? seamless::PointerInput::Action::ButtonDown : seamless::PointerInput::Action::ButtonUp;
            in.button = button;
            track(s.agent->sendPointer(window, in));
        }
        s.agentButtons = p.buttons() & 0x1f;
        // 120 units per notch; positive wheel_delta_y scrolls up, agent steps are positive = down / right.
        s.agentWheelX += p.wheel_delta_x();
        s.agentWheelY += p.wheel_delta_y();
        const int stepsX = s.agentWheelX / 120, stepsY = s.agentWheelY / 120;
        if (stepsX != 0 || stepsY != 0) {
            s.agentWheelX -= stepsX * 120;
            s.agentWheelY -= stepsY * 120;
            in.action = seamless::PointerInput::Action::Wheel;
            in.button = 0;
            in.wheelX = stepsX;
            in.wheelY = -stepsY;
            track(s.agent->sendPointer(window, in));
        }
    }
    if (sent) {
        ++s.inputForwarded;
        count("input_forwarded");
        count("seamless_input_injected");
    }
    return true;
}

// Releases whatever the agent path still holds down (focus change, shield, ReleaseAll).
void Core::agentReleaseInput(SessionRt& s) {
    if (!s.agent)
        return;
    for (const auto& [identity, held] : s.agentKeysDown)
        (void)s.agent->sendKey(held.window, seamless::KeyInput{held.keysym, false, 0, held.code});
    s.agentKeysDown.clear();
    if (s.agentButtons != 0 && s.agentPointerWindow != 0) {
        static constexpr std::pair<std::uint32_t, std::uint8_t> kButtons[] = {{v1::POINTER_BUTTON_MASK_LEFT, 1},
                                                                              {v1::POINTER_BUTTON_MASK_MIDDLE, 2},
                                                                              {v1::POINTER_BUTTON_MASK_RIGHT, 3},
                                                                              {v1::POINTER_BUTTON_MASK_BACK, 8},
                                                                              {v1::POINTER_BUTTON_MASK_FORWARD, 9}};
        seamless::PointerInput in;
        in.action = seamless::PointerInput::Action::ButtonUp;
        in.x = s.agentPointerX;
        in.y = s.agentPointerY;
        for (const auto& [mask, button] : kButtons)
            if (s.agentButtons & mask) {
                in.button = button;
                (void)s.agent->sendPointer(s.agentPointerWindow, in);
            }
    }
    s.agentButtons = 0;
}

Status Core::agentWindowCommand(SessionRt& s, const v1::WindowCommand& cmd) {
    if (!s.agent)
        return fail(ErrorCode::Unavailable, "no seamless agent for this session");
    const auto id = cmd.window_id();
    Result<std::uint64_t> r = fail(ErrorCode::Unsupported, "window action not supported by the seamless agent");
    auto current = s.windows.find(id);
    seamless::Rect rect;
    if (current != s.windows.end()) {
        rect.x = current->second.rect().x();
        rect.y = current->second.rect().y();
        rect.w = static_cast<std::int32_t>(current->second.rect().width());
        rect.h = static_cast<std::int32_t>(current->second.rect().height());
    }
    const auto clampDim = [](std::uint32_t v) { return static_cast<std::int32_t>(std::min<std::uint32_t>(v, 32767)); };
    // Shared window state of protocol v3 (ADR 0010): size, maximised, fullscreen. Size-only requests never
    // carry a position, so no client can move a window another client arranged differently.
    const bool v3 = s.agentProtocol >= 3 && s.agentWindowStates;
    const bool desktop = cmd.desktop_mode();
    const seamless::Size size{clampDim(cmd.rect().width()), clampDim(cmd.rect().height())};
    const auto v3Only = [&](const char* what) -> Result<std::uint64_t> {
        return fail(ErrorCode::Unsupported, std::string(what) + " needs a protocol v3 seamless agent on the endpoint");
    };
    auto sizeOnly = [&]() -> Result<std::uint64_t> {
        if (size.empty())
            return fail(ErrorCode::InvalidArgument, "resize needs a width and a height");
        if (v3)
            return s.agent->resize(id, size);
        rect.w = size.w;  // v2 agent: move_resize at the window's current remote position
        rect.h = size.h;
        return s.agent->moveResize(id, rect);
    };
    switch (cmd.action()) {
        case v1::WINDOW_ACTION_FOCUS:
            r = s.agent->focus(id);
            break;
        case v1::WINDOW_ACTION_SET_APP_VOLUME:
            if (s.agentProtocol < 3 || !s.agentAppAudio)
                return fail(ErrorCode::Unsupported, "the Host does not control app audio");
            if (!cmd.has_volume_percent() || cmd.volume_percent() > 100)
                return fail(ErrorCode::InvalidArgument, "volume must be in the range 0 to 100");
            r = s.agent->setAppVolume(id, static_cast<int>(cmd.volume_percent()));
            break;
        case v1::WINDOW_ACTION_MUTE_APP:
        case v1::WINDOW_ACTION_UNMUTE_APP:
            if (s.agentProtocol < 3 || !s.agentAppAudio)
                return fail(ErrorCode::Unsupported, "the Host does not control app audio");
            r = s.agent->muteApp(id, cmd.action() == v1::WINDOW_ACTION_MUTE_APP);
            break;
        case v1::WINDOW_ACTION_CLOSE:
            r = s.agent->close(id);
            break;
        case v1::WINDOW_ACTION_MINIMIZE:
            if (desktop) {
                // Minimised is LOCAL state of a desktop-mode client: the window stays as it is on the
                // endpoint (and for every other client); this controller only stops its stream.
                s.windowTiers[id] = v1::VISIBILITY_TIER_HIDDEN_PERSISTENT;
                applyWindowTier(s, id);
                count("desktop_local_minimise");
                return {};
            }
            r = s.agent->minimise(id);
            break;
        case v1::WINDOW_ACTION_MOVE:
            if (desktop)
                return fail(ErrorCode::PermissionDenied,
                            "desktop-mode clients never move a remote window (position is local)");
            rect.x = cmd.rect().x();
            rect.y = cmd.rect().y();
            r = s.agent->moveResize(id, rect);
            break;
        case v1::WINDOW_ACTION_RESIZE:
            r = sizeOnly();
            break;
        case v1::WINDOW_ACTION_MOVE_RESIZE:
            if (desktop) {  // the position is dropped
                r = sizeOnly();
                break;
            }
            rect = seamless::Rect{cmd.rect().x(), cmd.rect().y(), clampDim(cmd.rect().width()),
                                  clampDim(cmd.rect().height())};
            r = s.agent->moveResize(id, rect);
            break;
        case v1::WINDOW_ACTION_MAXIMIZE:
            r = v3 ? s.agent->maximise(id, size) : v3Only("maximise");
            break;
        case v1::WINDOW_ACTION_RESTORE:
            r = v3 ? s.agent->restore(id) : v3Only("restore");
            break;
        case v1::WINDOW_ACTION_FULLSCREEN:
            r = v3 ? s.agent->setFullscreen(id, true) : v3Only("fullscreen");
            break;
        case v1::WINDOW_ACTION_UNFULLSCREEN:
            r = v3 ? s.agent->setFullscreen(id, false) : v3Only("fullscreen");
            break;
        default:
            break;
    }
    if (!r)
        return std::unexpected(r.error());
    count("seamless_window_commands");
    return {};
}

std::string Core::seamlessDetailText(const SessionRt& s) {
    if (s.seamlessInputState.empty())
        return s.seamlessDetail;
    return s.seamlessDetail + "; input=" + s.seamlessInputState +
           (s.seamlessInputReason.empty() ? std::string() : ": " + s.seamlessInputReason);
}

}  // namespace remotewm::core
