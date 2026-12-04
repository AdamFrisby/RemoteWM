// Seamless-window agent wiring (ADR 0009): when a connection profile carries the
// protocol option `seamless_agent=tcp:<loopback port>` or `seamless_agent=unix:<path>`, core runs a
// seamless::AgentClient while the session is live, relays its window events as RemoteWindow
// StateEvents tagged with the session, and routes WindowCommand to it.
// agent_client.h declares a member named `emit`; it must precede every Qt header.
#include "rws/seamless/agent_client.h"

#include "core.h"
#include "persist.h"
#include "rws/base/log.h"

namespace rws::core {

namespace {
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
    if (w.state.mapped) flags |= v1::WINDOW_STATE_FLAG_VISIBLE;
    if (w.state.focused) flags |= v1::WINDOW_STATE_FLAG_FOCUSED;
    if (w.state.minimised) flags |= v1::WINDOW_STATE_FLAG_MINIMIZED;
    if (w.state.maximised) flags |= v1::WINDOW_STATE_FLAG_MAXIMIZED;
    if (w.state.fullscreen) flags |= v1::WINDOW_STATE_FLAG_FULLSCREEN;
    if (w.state.modal) flags |= v1::WINDOW_STATE_FLAG_MODAL;
    if (w.state.overrideRedirect || t.role != seamless::SurfaceRole::TopLevel) flags |= v1::WINDOW_STATE_FLAG_POPUP;
    if (w.frame.top > 0) flags |= v1::WINDOW_STATE_FLAG_DECORATED;
    out.set_state_flags(flags);
    out.set_z_order(0xffffffffu - w.stacking);  // proto: smaller = closer to the top
    out.set_parent_window_id(w.parent ? w.parent : t.attachedTo);
    out.set_pid(w.pid);
    return out;
}
}  // namespace

void Core::startAgent(SessionRt& s) {
    stopAgent(s);
    auto it = s.profile.protocol_options().find("seamless_agent");
    if (it == s.profile.protocol_options().end() || it->second.empty()) return;
    const std::string& loc = it->second;
    seamless::AgentEndpoint ep;
    if (loc.rfind("tcp:", 0) == 0) {
        const long port = std::strtol(loc.c_str() + 4, nullptr, 10);
        if (port <= 0 || port > 65535) {
            log::warn("core.seamless", "agent.bad_locator", {{"session", s.id.toString()}});
            return;
        }
        ep = seamless::AgentEndpoint::tcp(static_cast<std::uint16_t>(port));
    } else if (loc.rfind("unix:", 0) == 0) {
        ep = seamless::AgentEndpoint::unixSocket(loc.substr(5));
    } else {
        log::warn("core.seamless", "agent.bad_locator", {{"session", s.id.toString()}});
        return;
    }
    auto agent = std::make_shared<seamless::AgentClient>(ep, s.id, persist::idFromBytes<EndpointId>(s.endpointKey));
    if (auto st = agent->start(); !st) {
        log::warn("core.seamless", "agent.start_failed", {{"session", s.id.toString()}, {"reason", st.error().message}});
        return;
    }
    s.agent = std::move(agent);
    if (!s.agentTimer) {
        s.agentTimer = new QTimer(this);
        const std::string key = s.key;
        connect(s.agentTimer, &QTimer::timeout, this, [this, key] {
            if (auto* sp = sessionByKey(key)) pollAgent(*sp);
        });
    }
    s.agentTimer->start(50);
    count("seamless_agents_started");
}

void Core::stopAgent(SessionRt& s) {
    if (s.agentTimer) s.agentTimer->stop();
    if (!s.agent) return;
    s.agent->stop();
    s.agent.reset();
    if (s.caps.seamless_windows()) s.caps.set_seamless_windows(false);
}

void Core::pollAgent(SessionRt& s) {
    if (!s.agent) return;
    for (const auto& ev : s.agent->drainEvents()) {
        if (const auto* c = std::get_if<seamless::ConnectionChanged>(&ev)) {
            const bool up = c->state == seamless::AgentConnectionState::Connected;
            log::info("core.seamless", "agent.state",
                      {{"session", s.id.toString()}, {"state", seamless::toString(c->state)}});
            if (s.caps.seamless_windows() != up) {
                s.caps.set_seamless_windows(up);
                s.haveCaps = true;
                publishSession(s);
            }
        } else if (const auto* w = std::get_if<seamless::WindowEvent>(&ev)) {
            const std::uint64_t id = w->tracked.window.id;
            v1::StateEvent out;
            if (w->kind == seamless::WindowEvent::Kind::Removed) {
                if (s.windows.erase(id) == 0) continue;
                out.mutable_window_removed()->set_session_id(s.key);
                out.mutable_window_removed()->set_window_id(id);
            } else {
                if (s.windows.size() >= 1024 && !s.windows.count(id)) continue;
                const bool isNew = !s.windows.count(id);
                auto pw = toProtoWindow(w->tracked, s.key);
                s.windows[id] = pw;
                if (isNew) *out.mutable_window_added()->mutable_window() = pw;
                else *out.mutable_window_changed()->mutable_window() = pw;
            }
            count("seamless_window_events");
            broadcast(std::move(out));
        }
    }
}

Status Core::agentWindowCommand(SessionRt& s, const v1::WindowCommand& cmd) {
    if (!s.agent) return fail(ErrorCode::Unavailable, "no seamless agent for this session");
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
    switch (cmd.action()) {
        case v1::WINDOW_ACTION_FOCUS: r = s.agent->focus(id); break;
        case v1::WINDOW_ACTION_CLOSE: r = s.agent->close(id); break;
        case v1::WINDOW_ACTION_MINIMIZE: r = s.agent->minimise(id); break;
        case v1::WINDOW_ACTION_MOVE:
            rect.x = cmd.rect().x();
            rect.y = cmd.rect().y();
            r = s.agent->moveResize(id, rect);
            break;
        case v1::WINDOW_ACTION_RESIZE:
            rect.w = clampDim(cmd.rect().width());
            rect.h = clampDim(cmd.rect().height());
            r = s.agent->moveResize(id, rect);
            break;
        case v1::WINDOW_ACTION_MOVE_RESIZE:
            rect = seamless::Rect{cmd.rect().x(), cmd.rect().y(), clampDim(cmd.rect().width()), clampDim(cmd.rect().height())};
            r = s.agent->moveResize(id, rect);
            break;
        default: break;  // maximize / restore: not offered by the agent client
    }
    if (!r) return std::unexpected(r.error());
    return {};
}

}  // namespace rws::core
