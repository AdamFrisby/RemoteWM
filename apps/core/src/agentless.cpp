// Agentless tier (ADR 0011): RDP RemoteApp (RAIL) sessions and endpoint tiers.
//
//  - Profile option `seamless` = rail | auto | off (default off). `auto` asks the worker for RemoteApp only when the
//    profile pins at least one RemoteApp; when the worker reports RailStatus{refused}, core reconnects the session
//    once as a full desktop (`fallback`) and remembers that for the endpoint until its profile changes.
//  - RAIL windows arrive from the worker as WindowAdded/Changed/Removed (crops of the desktop surface): they reach
//    clients through the existing RemoteWindow path with Session.seamless_source = "rail".
//  - The launcher of a RemoteApp endpoint is its pinned list (ConnectionProfile.remote_apps): ListApps answers it
//    from the profile, LaunchApp sends LaunchRemoteApp to the worker (never a shell; arguments quoted by core).
#include <QTimer>
#include <algorithm>
#include <cctype>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"

namespace remotewm::core {

namespace {
const char* kLog = "core.agentless";
constexpr qint64 kRailLaunchTimeoutMs = 30000;
constexpr int kMaxRemoteApps = 64;

std::string clean(const std::string& in, std::size_t max = 256) {
    std::string out;
    out.reserve(std::min(in.size(), max));
    for (unsigned char c : in) {
        if (out.size() >= max)
            break;
        if (c >= 0x20 && c != 0x7f)
            out.push_back(static_cast<char>(c));
    }
    return out;
}
bool hasControl(const std::string& s) {
    return std::any_of(s.begin(), s.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}
std::string option(const v1::ConnectionProfile& p, const char* key) {
    auto it = p.protocol_options().find(key);
    return it == p.protocol_options().end() ? std::string() : it->second;
}
const v1::ConnectionProfile* defaultProfile(const v1::Endpoint& e) {
    const v1::ConnectionProfile* p = nullptr;
    for (const auto& cp : e.profiles())
        if (!p || cp.is_default())
            p = &cp;
    return p;
}
// A display name for a program: "notepad" for C:\Windows\notepad.exe, "calc" for ||calc.
std::string programName(const std::string& program) {
    std::string n = program;
    if (n.starts_with("||"))
        return n.substr(2);
    if (auto slash = n.find_last_of("\\/"); slash != std::string::npos)
        n = n.substr(slash + 1);
    if (n.size() > 4) {
        std::string tail = n.substr(n.size() - 4);
        std::transform(tail.begin(), tail.end(), tail.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (tail == ".exe")
            n.resize(n.size() - 4);
    }
    return n;
}
// The id a RemoteApp gets when the user gives none: derived from its name, unique within the profile.
std::string makeAppId(const std::string& base, const v1::ConnectionProfile& p) {
    std::string id;
    for (unsigned char c : base)
        if (std::isalnum(c) || c == '.' || c == '_' || c == '-')
            id.push_back(static_cast<char>(std::tolower(c)));
    if (id.empty())
        id = "app";
    id = id.substr(0, 48);
    std::string candidate = id;
    for (int n = 2;; ++n) {
        bool taken = false;
        for (const auto& a : p.remote_apps())
            taken = taken || a.id() == candidate;
        if (!taken)
            return candidate;
        candidate = id + "-" + std::to_string(n);
    }
}
}  // namespace

// Exactly what CommandLineToArgvW / the MSVC runtime split back into the same arguments.
std::string windowsCommandLine(const std::vector<std::string>& args) {
    std::string out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (i)
            out.push_back(' ');
        if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) {
            out += a;
            continue;
        }
        out.push_back('"');
        std::size_t backslashes = 0;
        for (char c : a) {
            if (c == '\\') {
                ++backslashes;
                continue;
            }
            if (c == '"') {
                out.append(backslashes * 2 + 1, '\\');
                out.push_back('"');
            } else {
                out.append(backslashes, '\\');
                out.push_back(c);
            }
            backslashes = 0;
        }
        out.append(backslashes * 2, '\\');
        out.push_back('"');
    }
    return out;
}

Status Core::normaliseRemoteApps(v1::ConnectionProfile& p) const {
    if (p.remote_apps_size() > kMaxRemoteApps)
        return fail(ErrorCode::ResourceExhausted, "too many RemoteApps (64 at most)");
    if (auto mode = option(p, "seamless"); !mode.empty() && mode != "rail" && mode != "auto" && mode != "off")
        return fail(ErrorCode::InvalidArgument, "protocol option seamless must be rail, auto or off");
    if (p.remote_apps_size() > 0 && p.protocol() != v1::PROTOCOL_RDP && p.protocol() != v1::PROTOCOL_FAKE)
        return fail(ErrorCode::InvalidArgument, "RemoteApps need an RDP profile");
    for (int i = 0; i < p.remote_apps_size(); ++i) {
        v1::RemoteApp& a = *p.mutable_remote_apps(i);
        const std::string& prog = a.program();
        if (prog.empty() || prog.size() > 259 || hasControl(prog))
            return fail(ErrorCode::InvalidArgument,
                        "RemoteApp program must be 1..259 characters without control characters");
        if (prog.starts_with("||")) {
            const std::string alias = prog.substr(2);
            if (alias.empty() || alias.size() > 64 || !std::all_of(alias.begin(), alias.end(), [](unsigned char c) {
                    return std::isalnum(c) || c == ' ' || c == '_' || c == '.' || c == '-';
                }))
                return fail(ErrorCode::InvalidArgument,
                            "RemoteApp alias must be ||name (letters, digits, space, _ . -)");
        } else if (prog.find('"') != std::string::npos) {
            return fail(ErrorCode::InvalidArgument,
                        "RemoteApp program must not contain quotes (put arguments in args)");
        }
        if (a.working_dir().size() > 259 || hasControl(a.working_dir()))
            return fail(ErrorCode::InvalidArgument, "RemoteApp working directory out of range");
        if (a.args_size() > 64)
            return fail(ErrorCode::InvalidArgument, "too many RemoteApp arguments");
        std::size_t total = 0;
        for (const auto& arg : a.args()) {
            if (hasControl(arg))
                return fail(ErrorCode::InvalidArgument, "RemoteApp arguments must not contain control characters");
            total += arg.size() + 3;
        }
        if (total > 4000)
            return fail(ErrorCode::InvalidArgument, "RemoteApp arguments too long");
        if (a.name().size() > 128 || hasControl(a.name()))
            return fail(ErrorCode::InvalidArgument, "RemoteApp name out of range");
        if (a.name().empty())
            a.set_name(programName(prog).substr(0, 64));
        if (a.id().empty()) {
            std::string id = makeAppId(a.name(), p);
            a.set_id(id);
        }
        const std::string& id = a.id();
        if (id.size() > 64 || !std::all_of(id.begin(), id.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '.' || c == '_' || c == '-';
            }))
            return fail(ErrorCode::InvalidArgument, "RemoteApp id must be 1..64 of [A-Za-z0-9._-]");
        for (int j = 0; j < i; ++j)
            if (p.remote_apps(j).id() == id)
                return fail(ErrorCode::AlreadyExists, "duplicate RemoteApp id " + id);
    }
    return {};
}

// What the worker is asked for: rail | off. `auto` without pinned programs has nothing to launch and is a desktop.
std::string Core::effectiveRailMode(const SessionRt& s) const {
    // PROTOCOL_FAKE: the mock worker simulates a RemoteApp session for tests.
    if ((s.profile.protocol() != v1::PROTOCOL_RDP && s.profile.protocol() != v1::PROTOCOL_FAKE) ||
        !s.projectionKey.empty())
        return "off";
    const std::string mode = option(s.profile, "seamless");
    if (mode == "rail")
        return "rail";
    if (mode == "auto") {
        if (railFallback_.count(s.endpointKey))
            return "off";
        return s.profile.remote_apps_size() > 0 ? "rail" : "off";
    }
    return "off";
}

void Core::adjustConnectForRail(SessionRt& s, v1::Connect* c) {
    const std::string mode = effectiveRailMode(s);
    auto& opts = *c->mutable_protocol_options();
    opts["seamless"] = mode;
    // An initial program decides whether the server really serves RemoteApps (profile option rail.initial =
    // the id of a pinned RemoteApp).
    opts.erase("rail.initial");
    opts.erase("rail.initial_dir");
    opts.erase("rail.initial_args");
    if (mode == "rail") {
        // Windows ends a RemoteApp session that runs no program: the session starts with one. A launch that
        // brought the session up wins, then profile option rail.initial, then the first pinned RemoteApp.
        std::string initial = option(s.profile, "rail.initial");
        if (auto pl = railPendingLaunch_.find(s.endpointKey); pl != railPendingLaunch_.end())
            initial = pl->second.appId;
        if (initial.empty() && s.profile.remote_apps_size() > 0)
            initial = s.profile.remote_apps(0).id();
        for (const auto& a : s.profile.remote_apps())
            if (!initial.empty() && a.id() == initial) {
                opts["rail.initial"] = a.program();
                if (!a.working_dir().empty())
                    opts["rail.initial_dir"] = a.working_dir();
                if (a.args_size())
                    opts["rail.initial_args"] = windowsCommandLine({a.args().begin(), a.args().end()});
            }
        c->set_seamless_windows(true);
    }
    s.railState = mode == "rail" ? "negotiating" : (railFallback_.count(s.endpointKey) ? "fallback" : "off");
    s.railDetail = railFallback_.count(s.endpointKey) ? railFallback_.at(s.endpointKey) : std::string();
    if (s.profile.protocol() != v1::PROTOCOL_RDP && s.profile.protocol() != v1::PROTOCOL_FAKE)
        s.railState.clear();
}

bool Core::railActive(const SessionRt& s) const {
    return s.railState == "active";
}

// RemoteApp seamless state on the session (an agent, when there is one, wins: it is the richer source).
void Core::applyRailSeamless(SessionRt& s) {
    if (s.agent)
        return;
    if (railActive(s)) {
        s.seamlessMode = "region_carved";
        s.seamlessDetail = "RemoteApp (RAIL): windows are crops of the RDP session surface";
        s.seamlessInputState = "owner";
        s.seamlessInputReason.clear();
    } else if (s.railState == "refused" || s.railState == "fallback" || s.railState == "negotiating") {
        s.seamlessMode = "unsupported";
        s.seamlessDetail = s.railState == "negotiating" ? "RemoteApp: negotiating" : "RemoteApp: " + s.railDetail;
    }
}

void Core::onRailStatus(SessionRt& s, const v1::RailStatus& st) {
    const std::string state = clean(st.state(), 32);
    const std::string detail = clean(st.detail(), 400);
    if (state != "off" && state != "negotiating" && state != "active" && state != "refused") {
        count("worker_protocol_violations");
        return;
    }
    s.railState = state;
    s.railDetail = detail;
    log::info(kLog, "rail.status",
              {{"session", s.id.toString()}, {"state", state}, {"detail", detail}, {"build", st.server_build()}});
    count("rail_status_" + state);
    if (state == "refused" && option(s.profile, "seamless") == "auto" && !railFallback_.count(s.endpointKey) &&
        s.projectionKey.empty()) {
        // auto: the server will not serve RemoteApps; reconnect once as a full desktop.
        railFallback_[s.endpointKey] = detail.empty() ? "the server refused RemoteApp" : detail;
        notify(
            "info",
            "RemoteApp is not available on this host (" + railFallback_[s.endpointKey] + "); showing the full desktop",
            s.endpointKey);
        audit(storage::AuditEventType::Connect, "rail.fallback", s.endpointKey, s.key, {{"reason", detail}});
        const std::string endpointKey = s.endpointKey;
        QTimer::singleShot(0, this, [this, endpointKey] {
            auto eit = endpoints_.find(endpointKey);
            if (eit == endpoints_.end())
                return;
            const v1::Endpoint copy = eit->second;
            if (auto* sp = sessionForEndpoint(endpointKey))
                (void)disconnectSession(*sp, v1::DISCONNECT_REASON_POLICY);
            (void)connectEndpoint(copy, false);
        });
    } else if (state == "refused") {
        notify("warn", "RemoteApp refused: " + detail, s.endpointKey);
    }
    applyRailSeamless(s);
    publishSession(s);
    publishEndpoint(s.endpointKey);
}

void Core::onRemoteAppLaunchResult(SessionRt& s, const v1::RemoteAppLaunchResult& r) {
    if (r.request_id() == 0) {  // the session's initial program: answers a launch that connected the session
        auto pl = railPendingLaunch_.find(s.endpointKey);
        if (pl == railPendingLaunch_.end()) {
            if (r.error().code() != v1::ERROR_CODE_OK)
                notify("warn", "RemoteApp did not start: " + clean(r.error().message(), 300), s.endpointKey);
            return;
        }
        s.railLaunches[0] = {pl->second.clientSerial, pl->second.requestId};
        railPendingLaunch_.erase(pl);
    }
    auto it = s.railLaunches.find(r.request_id());
    if (it == s.railLaunches.end())
        return;
    const auto p = it->second;
    s.railLaunches.erase(it);
    const bool ok = r.error().code() == v1::ERROR_CODE_OK;
    count(ok ? "rail_launch_ok" : "rail_launch_failed");
    if (!ok)
        log::warn(kLog, "rail.launch_failed",
                  {{"session", s.id.toString()}, {"result", r.rail_result()}, {"reason", clean(r.error().message())}});
    auto* c = clientBySerial(p.clientSerial);
    if (!c || p.requestId == 0) {
        if (!ok)
            notify("warn", "RemoteApp did not start: " + clean(r.error().message(), 300), s.endpointKey);
        return;
    }
    if (ok) {
        sendOk(*c, p.requestId);
        return;
    }
    ErrorCode code = ErrorCode::Unavailable;
    switch (r.error().code()) {
        case v1::ERROR_CODE_NOT_FOUND:
            code = ErrorCode::NotFound;
            break;
        case v1::ERROR_CODE_PERMISSION_DENIED:
            code = ErrorCode::PermissionDenied;
            break;
        case v1::ERROR_CODE_UNSUPPORTED:
            code = ErrorCode::Unsupported;
            break;
        case v1::ERROR_CODE_LOCKED:
            code = ErrorCode::Locked;
            break;
        default:
            break;
    }
    sendError(*c, p.requestId, Error{code, "RemoteApp did not start: " + clean(r.error().message(), 300)});
}

void Core::onWorkerWindowIcon(SessionRt& s, const v1::WindowIconData& ic) {
    if (ic.width() == 0 || ic.height() == 0 || ic.width() > 64 || ic.height() > 64 ||
        ic.bgra().size() != std::size_t{ic.width()} * ic.height() * 4 || ic.serial() == 0) {
        count("worker_protocol_violations");
        return;
    }
    if (!s.windows.count(ic.window_id()) && s.windowIcons.size() >= 1024)
        return;
    auto& icon = s.windowIcons[ic.window_id()];
    icon.serial = ic.serial();
    icon.width = ic.width();
    icon.height = ic.height();
    icon.argb = ic.bgra();  // the GetWindowIcon format: B,G,R,A per pixel, straight alpha
}

Status Core::railWindowCommand(SessionRt& s, const v1::WindowCommand& in) {
    v1::WindowCommand wc = in;
    if (wc.desktop_mode()) {
        switch (wc.action()) {
            case v1::WINDOW_ACTION_MOVE:
                return fail(ErrorCode::PermissionDenied, "desktop mode: window positions are local");
            case v1::WINDOW_ACTION_MOVE_RESIZE:
                wc.set_action(v1::WINDOW_ACTION_RESIZE);
                break;
            case v1::WINDOW_ACTION_MINIMIZE:
                count("desktop_local_minimise");
                return {};  // local presentation state; a crop has no stream to pause
            default:
                break;
        }
    }
    if (wc.action() == v1::WINDOW_ACTION_FULLSCREEN || wc.action() == v1::WINDOW_ACTION_UNFULLSCREEN)
        return fail(ErrorCode::Unsupported, "RemoteApp windows cannot be made full screen");
    if ((wc.action() == v1::WINDOW_ACTION_RESIZE || wc.action() == v1::WINDOW_ACTION_MOVE_RESIZE) &&
        (wc.rect().width() == 0 || wc.rect().height() == 0))
        return fail(ErrorCode::InvalidArgument, "resize needs a size");
    v1::CoreToWorker m;
    *m.mutable_window_command() = wc;
    count("rail_window_commands");
    return sendToWorker(s, m) ? Status{} : fail(ErrorCode::Unavailable, "worker not reachable");
}

const v1::ConnectionProfile* Core::remoteAppProfile(const std::string& endpointKey) const {
    auto eit = endpoints_.find(endpointKey);
    if (eit == endpoints_.end())
        return nullptr;
    const v1::ConnectionProfile* p = defaultProfile(eit->second);
    if (!p || (p->protocol() != v1::PROTOCOL_RDP && p->protocol() != v1::PROTOCOL_FAKE))
        return nullptr;
    const std::string mode = option(*p, "seamless");
    if ((mode != "rail" && mode != "auto") || p->remote_apps_size() == 0)
        return nullptr;
    return p;
}

bool Core::listRemoteApps(const v1::ListAppsRequest& req, v1::ListAppsResponse* out) const {
    const v1::ConnectionProfile* p = remoteAppProfile(req.endpoint_id());
    auto* s = const_cast<Core*>(this)->sessionForEndpoint(req.endpoint_id());
    if (!p || (s && s->agent))
        return false;
    out->set_endpoint_id(req.endpoint_id());
    out->set_from_cache(false);
    out->set_total(static_cast<std::uint32_t>(p->remote_apps_size()));
    for (int i = static_cast<int>(std::min<std::uint32_t>(req.offset(), 1u << 20)); i < p->remote_apps_size(); ++i) {
        const auto& a = p->remote_apps(i);
        auto* info = out->add_apps();
        info->set_id(a.id());
        info->set_name(a.name());
        info->set_comment(a.program());
        info->add_categories("RemoteApp");
    }
    out->set_next_offset(0);
    return true;
}

Status Core::launchRemoteApp(ClientState& c, std::uint64_t id, const v1::LaunchAppRequest& req, bool* handled) {
    const v1::ConnectionProfile* p = remoteAppProfile(req.endpoint_id());
    auto* s = sessionForEndpoint(req.endpoint_id());
    if (!p || (s && s->agent))
        return {};
    *handled = true;
    const v1::RemoteApp* app = nullptr;
    for (const auto& a : p->remote_apps())
        if (a.id() == req.app_id())
            app = &a;
    if (!app)
        return fail(ErrorCode::NotFound, "the endpoint has no RemoteApp with that id");
    if (!s || !session::isConnected(s->sm.state())) {
        // Not connected: connect, with this program as the session's initial one (answered by its result).
        auto eit = endpoints_.find(req.endpoint_id());
        if (eit == endpoints_.end() || railFallback_.count(req.endpoint_id()))
            return fail(ErrorCode::Unavailable, "the endpoint is not connected");
        if (shieldActive())
            return fail(ErrorCode::Unavailable, "shield is active");
        railPendingLaunch_[req.endpoint_id()] = {app->id(), c.serial, id};
        const v1::Endpoint copy = eit->second;
        if (s && s->sm.state() != session::SessionState::Offline)
            (void)disconnectSession(*s, v1::DISCONNECT_REASON_USER);
        if (auto st = connectEndpoint(copy, true); !st) {
            railPendingLaunch_.erase(req.endpoint_id());
            return st;
        }
        audit(storage::AuditEventType::AppLaunch, "app.launch", req.endpoint_id(), {},
              {{"app", app->id()}, {"kind", "remoteapp"}});
        count("rail_launches_connecting");
        return {};
    }
    if (!railActive(*s))
        return fail(s->railState == "negotiating" ? ErrorCode::Unavailable : ErrorCode::Unsupported,
                    s->railState == "negotiating" ? "RemoteApp is still being negotiated"
                                                  : "this session is not a RemoteApp session (" +
                                                        (s->railDetail.empty() ? s->railState : s->railDetail) + ")");
    if (auto gate = windowGate(*s); !gate) {
        count("desktop_app_launch_refused");
        return gate;
    }
    if (s->railLaunches.size() >= 16)
        return fail(ErrorCode::ResourceExhausted, "too many RemoteApp launches pending");
    const std::uint64_t rq = ++railLaunchSeq_;
    v1::CoreToWorker m;
    auto* l = m.mutable_launch_remote_app();
    l->set_request_id(rq);
    l->set_program(app->program());
    l->set_working_dir(app->working_dir());
    if (app->args_size())
        l->set_arguments(windowsCommandLine({app->args().begin(), app->args().end()}));
    if (!sendToWorker(*s, m))
        return fail(ErrorCode::Unavailable, "worker not reachable");
    audit(storage::AuditEventType::AppLaunch, "app.launch", s->endpointKey, s->key,
          {{"app", app->id()}, {"kind", "remoteapp"}});
    count("rail_launches");
    log::info(kLog, "rail.launch", {{"session", s->id.toString()}, {"app", app->id()}});
    s->railLaunches[rq] = {c.serial, id};
    const std::string key = s->key;
    QTimer::singleShot(kRailLaunchTimeoutMs, this, [this, key, rq] {
        auto* sp = sessionByKey(key);
        if (!sp)
            return;
        auto it = sp->railLaunches.find(rq);
        if (it == sp->railLaunches.end())
            return;
        const auto pend = it->second;
        sp->railLaunches.erase(it);
        if (auto* cl = clientBySerial(pend.clientSerial); cl && pend.requestId)
            sendError(*cl, pend.requestId, Error{ErrorCode::Timeout, "the host did not answer the RemoteApp launch"});
    });
    return {};
}

void Core::railSessionReset(SessionRt& s, const std::string& why) {
    for (const auto& [rq, p] : s.railLaunches)
        if (auto* c = clientBySerial(p.clientSerial); c && p.requestId)
            sendError(*c, p.requestId, Error{ErrorCode::Unavailable, why});
    s.railLaunches.clear();
    if (s.railState == "active" || s.railState == "negotiating")
        s.railState = "off";
}

// ---------------- tiers (ADR 0011 decision 4: decided from what answers) ----------------

void Core::fillTier(const v1::Endpoint& e, v1::EndpointStatus* st) const {
    const v1::ConnectionProfile* p = defaultProfile(e);
    const SessionRt* s = nullptr;
    for (const auto& [k, sp] : sessions_)
        if (sp->endpointKey == e.id() && sp->projectionKey.empty())
            s = sp.get();
    bool host = s && s->agent && s->agentProtocol >= 1;
    if (const auto comp = companionForEndpoint(e.id()))
        for (auto sc : comp->record.grantedScopes)
            host = host || std::string(companion_client::toString(sc)) == "seamless" ||
                   std::string(companion_client::toString(sc)) == "stream";
    // The mock worker stands in for RDP when it says so (mock.caps_protocol=rdp; tests).
    const bool rdp = p && (p->protocol() == v1::PROTOCOL_RDP ||
                           (p->protocol() == v1::PROTOCOL_FAKE && option(*p, "mock.caps_protocol") == "rdp"));
    const bool vnc = p && p->protocol() == v1::PROTOCOL_VNC;
    const bool railOn = s && s->railState == "active";
    const std::string mode = p ? option(*p, "seamless") : std::string();
    const bool railRefused = s && (s->railState == "refused" || s->railState == "fallback");
    const bool railWanted = rdp && (mode == "rail" || (mode == "auto" && p->remote_apps_size() > 0)) &&
                            !railFallback_.count(e.id()) && !railRefused;
    if (host) {
        st->set_tier("remotewm_host");
        st->set_tier_label("RemoteWM Host");
    } else if (rdp && (railOn || railWanted)) {
        st->set_tier("agentless_rdp_remoteapp");
        st->set_tier_label("Agentless (RDP + RemoteApp)");
        st->set_tier_upgrade(
            "Installing remotewm-host would add: per-window streaming (no overlap between windows), several "
            "controllers "
            "at once with presence, the host's application catalogue, host statistics and wake relay.");
    } else if (rdp) {
        st->set_tier("agentless_rdp");
        st->set_tier_label("Agentless (RDP)");
        st->set_tier_upgrade(
            "Installing remotewm-host would add: the host's application windows as separate windows in Desktop mode, "
            "several controllers at once with presence, the application catalogue, host statistics and wake relay. "
            "Without installing anything, RemoteApp (seamless=rail) gives seamless windows where the host allows it.");
    } else if (vnc) {
        st->set_tier("agentless_vnc");
        st->set_tier_label("Agentless (VNC)");
        st->set_tier_upgrade(
            "Installing remotewm-host would add: the host's application windows as separate windows in Desktop mode, "
            "several controllers at once with presence, the application catalogue, host statistics and wake relay.");
    }
    if (s && s->agent && s->seamlessMode != "unsupported" && !s->seamlessMode.empty())
        st->set_seamless_source("agent");
    else if (railOn)
        st->set_seamless_source("rail");
}

}  // namespace remotewm::core
