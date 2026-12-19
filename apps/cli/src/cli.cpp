#include "cli.h"

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QThread>
#include <algorithm>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>

#include "core_api.pb.h"
#include "remotewm/base/ids.h"
#include "remotewm/ipc/client.h"
#include "remotewm/ipc/paths.h"
#include "zip_writer.h"

namespace remotewm::cli {
namespace {

constexpr const char* kCliVersion = "0.1.0";

// ---------------------------------------------------------------- failures

struct Failure {
    int exit = kExitFailure;
    std::string code;  // stable machine identifier
    std::string message;
};
template <typename T>
using R = std::expected<T, Failure>;

std::unexpected<Failure> bad(int exit, std::string code, std::string message) {
    return std::unexpected(Failure{exit, std::move(code), std::move(message)});
}
std::unexpected<Failure> usageError(std::string message) {
    return bad(kExitUsage, "usage", std::move(message));
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// "SESSION_STATE_CONNECTED_FOCUSED" -> "connected-focused"
std::string enumStr(const std::string& protoName, const std::string& prefix) {
    std::string s = protoName.starts_with(prefix) ? protoName.substr(prefix.size()) : protoName;
    s = lower(s);
    std::replace(s.begin(), s.end(), '_', '-');
    return s;
}
std::string str(v1::Protocol v) {
    return enumStr(v1::Protocol_Name(v), "PROTOCOL_");
}
std::string str(v1::OsFamily v) {
    return enumStr(v1::OsFamily_Name(v), "OS_FAMILY_");
}
std::string str(v1::TrustZone v) {
    return enumStr(v1::TrustZone_Name(v), "TRUST_ZONE_");
}
std::string str(v1::SessionMode v) {
    return enumStr(v1::SessionMode_Name(v), "SESSION_MODE_");
}
std::string str(v1::SessionState v) {
    return enumStr(v1::SessionState_Name(v), "SESSION_STATE_");
}
std::string str(v1::Reachability v) {
    return enumStr(v1::Reachability_Name(v), "REACHABILITY_");
}
std::string str(v1::ProjectionState v) {
    return enumStr(v1::ProjectionState_Name(v), "PROJECTION_STATE_");
}
std::string str(v1::DesktopProjectionMode v) {
    return enumStr(v1::DesktopProjectionMode_Name(v), "DESKTOP_PROJECTION_MODE_");
}
std::string str(v1::ErrorCode v) {
    return enumStr(v1::ErrorCode_Name(v), "ERROR_CODE_");
}
std::string str(v1::CredentialKind v) {
    return enumStr(v1::CredentialKind_Name(v), "CREDENTIAL_KIND_");
}

std::string idStr(const std::string& bytes) {
    if (auto u = Uuid::fromBytes(bytes); u && !u->isNil())
        return u->toString();
    return {};
}
std::string shortId(const std::string& bytes) {
    return idStr(bytes).substr(0, 8);
}

int exitForCode(v1::ErrorCode code) {
    switch (code) {
        case v1::ERROR_CODE_UNSUPPORTED:
            return kExitUnsupported;
        case v1::ERROR_CODE_TIMEOUT:
            return kExitTimeout;
        case v1::ERROR_CODE_NOT_FOUND:
            return kExitNotFound;
        default:
            return kExitRejected;
    }
}
Failure fromProtoError(const v1::Error& e, const std::string& context) {
    std::string msg = context + ": " + (e.message().empty() ? str(e.code()) : e.message());
    return Failure{exitForCode(e.code()), str(e.code()), std::move(msg)};
}

// ---------------------------------------------------------------- JSON helpers

QString qs(const std::string& s) {
    return QString::fromStdString(s);
}
QJsonValue jid(const std::string& bytes) {
    auto s = idStr(bytes);
    return s.empty() ? QJsonValue() : QJsonValue(qs(s));
}
QJsonValue jerr(const v1::Error& e) {
    if (e.code() == v1::ERROR_CODE_OK)
        return QJsonValue();
    return QJsonObject{{"code", qs(str(e.code()))}, {"message", qs(e.message())}};
}
template <typename C, typename F>
QJsonArray jarr(const C& c, F f) {
    QJsonArray a;
    for (const auto& x : c)
        a.append(f(x));
    return a;
}

QJsonObject toJson(const v1::ConnectionProfile& p) {
    // credential_id is a reference only; no secret material exists on this API.
    return QJsonObject{{"id", jid(p.id())},
                       {"name", qs(p.name())},
                       {"protocol", qs(str(p.protocol()))},
                       {"host", qs(p.host())},
                       {"port", static_cast<int>(p.port())},
                       {"session_mode", qs(str(p.session_mode()))},
                       {"username", qs(p.username())},
                       {"domain", qs(p.domain())},
                       {"credential_id", jid(p.credential_id())},
                       {"require_encryption", p.security().require_encryption()},
                       {"is_default", p.is_default()}};
}
QJsonObject toJson(const v1::Endpoint& e) {
    return QJsonObject{
        {"id", jid(e.id())},
        {"name", qs(e.display_name())},
        {"alias", qs(e.alias())},
        {"os", qs(str(e.os_family()))},
        {"trust_zone", qs(e.trust_zone() == v1::TRUST_ZONE_CUSTOM ? e.trust_zone_name() : str(e.trust_zone()))},
        {"slot", static_cast<int>(e.slot())},
        {"colour", qs(e.colour())},
        {"addresses", jarr(e.addresses(), [](const std::string& a) { return QJsonValue(qs(a)); })},
        {"tags", jarr(e.tags(), [](const std::string& a) { return QJsonValue(qs(a)); })},
        {"wake_on_lan",
         QJsonObject{{"mac", qs(e.wake_on_lan().mac_address())}, {"relay", qs(e.wake_on_lan().relay_address())}}},
        {"profiles", jarr(e.profiles(), [](const v1::ConnectionProfile& p) { return QJsonValue(toJson(p)); })},
        {"reachability", qs(str(e.status().reachability()))},
        {"last_seen_unix_ms", static_cast<double>(e.status().last_seen_unix_ms())},
        {"session_ids", jarr(e.status().session_ids(), [](const std::string& s) { return jid(s); })},
        {"last_error", jerr(e.status().last_error())}};
}
QJsonObject toJson(const v1::Session& s) {
    return QJsonObject{{"id", jid(s.id())},
                       {"endpoint_id", jid(s.endpoint_id())},
                       {"profile_id", jid(s.connection_profile_id())},
                       {"state", qs(str(s.state()))},
                       {"remote_locked", s.remote_locked()},
                       {"remote_console", qs(s.remote_console())},
                       {"input_enabled", s.input_enabled()},
                       {"reconnect_attempt", static_cast<int>(s.reconnect_attempt())},
                       {"connected_since_unix_ms", static_cast<double>(s.connected_since_unix_ms())},
                       {"surface_count", s.surfaces_size()},
                       {"last_error", jerr(s.last_error())}};
}
QJsonObject toJson(const v1::Workspace& w) {
    return QJsonObject{{"id", jid(w.id())},
                       {"name", qs(w.name())},
                       {"slot", static_cast<int>(w.slot())},
                       {"active", w.active()},
                       {"topology_profile_id", jid(w.topology_profile_id())},
                       {"topology_class", qs(w.topology_class())},
                       {"zone_count", w.zones_size()},
                       {"tile_count", w.tiles_size()},
                       {"privacy_mode", w.privacy_mode()},
                       {"protected_layout", w.protected_layout()}};
}
QJsonObject toJson(const v1::DisplayInfo& d) {
    return QJsonObject{{"key", qs(d.key())},
                       {"name", qs(d.name())},
                       {"x", d.geometry().x()},
                       {"y", d.geometry().y()},
                       {"width", static_cast<double>(d.geometry().width())},
                       {"height", static_cast<double>(d.geometry().height())},
                       {"scale", d.scale()},
                       {"primary", d.primary()},
                       {"rotation_degrees", static_cast<int>(d.rotation_degrees())}};
}
QJsonObject toJson(const v1::TopologyProfile& t) {
    return QJsonObject{
        {"id", jid(t.id())},
        {"name", qs(t.name())},
        {"fingerprint", qs(t.fingerprint())},
        {"active", t.active()},
        {"zone_count", t.zones_size()},
        {"displays", jarr(t.topology().displays(), [](const v1::DisplayInfo& d) { return QJsonValue(toJson(d)); })}};
}
QJsonObject toJson(const v1::Projection& p) {
    return QJsonObject{{"id", jid(p.id())},
                       {"alias", qs(p.alias())},
                       {"endpoint_id", jid(p.endpoint_id())},
                       {"provider_id", qs(p.provider_id())},
                       {"virtual_desktop_id", jid(p.virtual_desktop_id())},
                       {"requested_mode", qs(str(p.requested_mode()))},
                       {"negotiated_mode", qs(str(p.negotiated_mode()))},
                       {"state", qs(str(p.state()))},
                       {"session_id", jid(p.session_id())},
                       {"transport", qs(str(p.transport()))},
                       {"state_detail", qs(p.state_detail())},
                       {"surface_id", jid(p.surface_id())},
                       {"source_name", qs(p.source_name())},
                       {"changes_physical_console", p.changes_physical_console()},
                       {"view_only", p.view_only()},
                       {"last_error", jerr(p.last_error())}};
}
QJsonObject toJson(const v1::VirtualDesktop& d) {
    return QJsonObject{{"id", jid(d.id())},
                       {"endpoint_id", jid(d.endpoint_id())},
                       {"provider_id", qs(d.provider_id())},
                       {"name", qs(d.display_name())},
                       {"provider", qs(d.provider())},
                       {"ordinal_hint", d.ordinal_hint()},
                       {"active", d.active()},
                       {"mode", qs(str(d.mode()))},
                       {"changes_physical_console", d.changes_physical_console()},
                       {"multiple_simultaneous", d.multiple_simultaneous()},
                       {"mode_label", qs(d.mode_label())},
                       {"last_observed_unix_ms", static_cast<double>(d.last_observed_unix_ms())},
                       {"permission_state", qs(d.permission_state())}};
}
QJsonObject toJson(const v1::FocusState& f) {
    return QJsonObject{{"workspace_id", jid(f.workspace_id())},
                       {"tile_id", jid(f.tile_id())},
                       {"session_id", jid(f.session_id())},
                       {"leader_active", f.leader_active()},
                       {"input_captured", f.input_captured()}};
}
QJsonObject toJson(const v1::GetStatusResponse& s) {
    return QJsonObject{{"core_version", qs(s.core_version())},
                       {"vault_locked", s.vault_locked()},
                       {"controller_locked", s.controller_locked()},
                       {"shield_active", s.shield_active()},
                       {"active_workspace_id", jid(s.active_workspace_id())},
                       {"active_topology_profile_id", jid(s.active_topology_profile_id())},
                       {"focus", toJson(s.focus())},
                       {"endpoint_count", static_cast<int>(s.endpoint_count())},
                       {"connected_session_count", static_cast<int>(s.connected_session_count())},
                       {"uptime_ms", static_cast<double>(s.uptime_ms())},
                       {"shell_attached", s.shell_attached()}};
}
QJsonObject toJson(const v1::CredentialInfo& c) {
    return QJsonObject{{"id", jid(c.id())},        {"name", qs(c.name())},      {"username", qs(c.username())},
                       {"domain", qs(c.domain())}, {"kind", qs(str(c.kind()))}, {"has_secret", c.has_secret()}};
}
QJsonObject toJson(const v1::AuditEvent& a) {
    return QJsonObject{{"id", static_cast<double>(a.id())},
                       {"unix_ms", static_cast<double>(a.unix_ms())},
                       {"category", qs(a.category())},
                       {"action", qs(a.action())},
                       {"endpoint_id", jid(a.endpoint_id())},
                       {"session_id", jid(a.session_id())},
                       {"detail", qs(a.detail())}};
}

std::string dump(const QJsonValue& v, bool compact = false) {
    const auto fmt = compact ? QJsonDocument::Compact : QJsonDocument::Indented;
    QByteArray b = v.isArray() ? QJsonDocument(v.toArray()).toJson(fmt) : QJsonDocument(v.toObject()).toJson(fmt);
    std::string s = b.toStdString();
    while (!s.empty() && s.back() == '\n')
        s.pop_back();
    return s;
}

// ---------------------------------------------------------------- tables

std::string table(const std::vector<std::string>& headers, const std::vector<std::vector<std::string>>& rows) {
    std::vector<std::size_t> w(headers.size());
    auto width = [](const std::string& s) { return static_cast<std::size_t>(qs(s).size()); };
    for (std::size_t i = 0; i < headers.size(); ++i)
        w[i] = width(headers[i]);
    for (const auto& r : rows)
        for (std::size_t i = 0; i < r.size() && i < w.size(); ++i)
            w[i] = std::max(w[i], width(r[i]));
    std::ostringstream o;
    auto line = [&](const std::vector<std::string>& r) {
        for (std::size_t i = 0; i < w.size(); ++i) {
            const std::string cell = i < r.size() ? (r[i].empty() ? "-" : r[i]) : "-";
            o << cell;
            if (i + 1 < w.size())
                o << std::string(w[i] - std::min(w[i], width(cell)) + 2, ' ');
        }
        o << '\n';
    };
    line(headers);
    for (const auto& r : rows)
        line(r);
    return o.str();
}
std::string yn(bool b) {
    return b ? "yes" : "no";
}

// ---------------------------------------------------------------- core connection

class Core {
public:
    Core(QString path, int rpcTimeoutMs) : client_(std::move(path)), rpcTimeoutMs_(rpcTimeoutMs) {
        client_.setAutoReconnect(false);
        QObject::connect(&client_, &ipc::Client::messageReceived, &client_, [this](const QByteArray& payload) {
            if (auto m = ipc::parseMessage<v1::CoreToClient>(payload); m && m->has_event())
                events_.push_back(std::move(*m->mutable_event()));
        });
    }

    R<void> connect() {
        const QString path = client_.path();
        const std::string hint =
            "remotewm-core is not running (no core answering on " + path.toStdString() +
            ").\nStart it with `remotewm-core` (or launch `remotewm-shell`, which starts it), or point "
            "--socket / REMOTEWM_CORE_SOCKET at the right socket.";
#ifndef _WIN32  // a named pipe has no file to look for (ADR 0016)
        if (!QFileInfo::exists(path))
            return bad(kExitCoreNotRunning, "core-not-running", hint);
#endif
        if (auto s = client_.connectBlocking(1500); !s) {
            if (s.error().code == ErrorCode::PermissionDenied)
                return bad(kExitCoreNotRunning, "core-not-running",
                           "refusing to talk to " + path.toStdString() + ": " + s.error().message);
            return bad(kExitCoreNotRunning, "core-not-running", hint);
        }
        v1::ClientToCore req;
        auto* h = req.mutable_hello();
        h->set_schema_version(v1::SCHEMA_VERSION_CURRENT);
        h->set_min_schema_version(v1::SCHEMA_VERSION_CURRENT);
        h->set_client_kind(v1::CLIENT_KIND_CLI);
        h->set_client_version(kCliVersion);
        auto resp = call(req, "handshake");
        if (!resp)
            return std::unexpected(resp.error());
        if (!resp->has_hello() || resp->hello().schema_version() != v1::SCHEMA_VERSION_CURRENT)
            return bad(kExitFailure, "version-mismatch",
                       "remotewm-core speaks an incompatible API version; upgrade remotewm and remotewm-core together");
        return {};
    }

    // Sends the request and returns the matching Response; core errors become failures.
    R<v1::Response> call(v1::ClientToCore& req, const std::string& context, int timeoutMs = 0) {
        const std::uint64_t id = ++nextId_;
        req.set_request_id(id);
        auto r = client_.call<v1::CoreToClient>(
            req, timeoutMs > 0 ? timeoutMs : rpcTimeoutMs_,
            [id](const v1::CoreToClient& m) { return m.has_response() && m.response().request_id() == id; });
        if (!r) {
            if (r.error().code == ErrorCode::Timeout)
                return bad(kExitTimeout, "timeout", context + ": remotewm-core did not answer in time");
            return bad(kExitCoreNotRunning, "core-not-running",
                       context + ": lost connection to remotewm-core (" + r.error().message + ")");
        }
        const auto& resp = r->response();
        if (resp.has_error() && resp.error().code() != v1::ERROR_CODE_OK)
            return std::unexpected(fromProtoError(resp.error(), context));
        return resp;
    }

    // Next state event, or nullopt on timeout. Failure when the connection is lost.
    R<std::optional<v1::StateEvent>> nextEvent(int timeoutMs) {
        QElapsedTimer t;
        t.start();
        for (;;) {
            if (!events_.empty()) {
                auto e = std::move(events_.front());
                events_.pop_front();
                return std::optional<v1::StateEvent>(std::move(e));
            }
            const int left = timeoutMs - static_cast<int>(t.elapsed());
            if (left <= 0)
                return std::optional<v1::StateEvent>();
            auto* c = client_.connection();
            if (!c || !c->isOpen())
                return bad(kExitCoreNotRunning, "core-not-running", "lost connection to remotewm-core");
            auto payload = c->waitForMessage(left);
            if (!payload) {
                if (payload.error().code == ErrorCode::Timeout)
                    return std::optional<v1::StateEvent>();
                return bad(kExitCoreNotRunning, "core-not-running", "lost connection to remotewm-core");
            }
            auto m = ipc::parseMessage<v1::CoreToClient>(*payload);
            if (!m)
                return bad(kExitFailure, "protocol-error", "malformed message from remotewm-core");
            if (m->has_event())
                events_.push_back(std::move(*m->mutable_event()));
        }
    }

private:
    ipc::Client client_;
    int rpcTimeoutMs_;
    std::uint64_t nextId_ = 0;
    std::deque<v1::StateEvent> events_;
};

// ---------------------------------------------------------------- context

struct Ctx {
    const ParsedArgs& a;
    Io& io;
    bool json;
    std::unique_ptr<Core> core;
    std::ostream& out() const { return *io.out; }
    std::ostream& err() const { return *io.err; }
    QString operand(int i) const { return a.positionals.value(i); }

    R<void> ensureCore() {
        if (core)
            return {};
        QString path = a.opt("socket");
        if (path.isEmpty())
            path = io.envSocket;
        if (path.isEmpty())
            path = ipc::coreSocketPath();
        auto c = std::make_unique<Core>(path, 5000);
        if (auto s = c->connect(); !s)
            return std::unexpected(s.error());
        core = std::move(c);
        return {};
    }
    // Emits either the JSON value or the human text.
    void emitResult(const QJsonValue& j, const std::string& human) const {
        if (json)
            out() << dump(j) << '\n';
        else
            out() << human << (human.empty() || human.back() == '\n' ? "" : "\n");
    }
    R<int> waitTimeoutMs() const {
        if (!a.options.contains("timeout"))
            return 30000;
        bool ok = false;
        const double s = a.opt("timeout").toDouble(&ok);
        if (!ok || s <= 0 || s > 86400)
            return usageError("--timeout expects a positive number of seconds");
        return static_cast<int>(s * 1000);
    }
};

#define REMOTEWM_TRY(var, expr) \
    auto var = (expr);          \
    if (!var)                   \
    return std::unexpected(var.error())
#define REMOTEWM_CHECK(expr)   \
    if (auto _s = (expr); !_s) \
    return std::unexpected(_s.error())

R<std::vector<v1::Endpoint>> listEndpoints(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_list_endpoints();
    REMOTEWM_TRY(resp, c.core->call(req, "list endpoints"));
    return std::vector<v1::Endpoint>(resp->list_endpoints().endpoints().begin(),
                                     resp->list_endpoints().endpoints().end());
}

template <typename T>
R<T> pick(const std::vector<T>& items, const std::vector<RefCandidate>& cands, const QString& ref,
          const std::string& what) {
    auto idx = resolveRef(cands, ref.toStdString(), what);
    if (!idx) {
        if (idx.error().code == ErrorCode::NotFound)
            return bad(kExitNotFound, "not-found", idx.error().message);
        return bad(kExitAmbiguous, "ambiguous", idx.error().message);
    }
    return items[*idx];
}

R<v1::Endpoint> resolveEndpoint(Ctx& c, const QString& ref) {
    REMOTEWM_TRY(eps, listEndpoints(c));
    std::vector<RefCandidate> cands;
    for (const auto& e : *eps)
        cands.push_back({e.id(), e.alias(), e.display_name(), e.slot()});
    return pick(*eps, cands, ref, "endpoint");
}

R<v1::InvokeCommandResponse> invoke(Ctx& c, const std::string& id, const std::map<std::string, std::string>& args,
                                    bool wait = false, int timeoutMs = 0) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    auto* inv = req.mutable_invoke_command();
    inv->set_command_id(id);
    for (const auto& [k, v] : args)
        (*inv->mutable_args())[k] = v;
    inv->set_wait(wait);
    REMOTEWM_TRY(resp, c.core->call(req, id, timeoutMs));
    if (!resp->has_invoke_command() || !resp->invoke_command().accepted())
        return bad(kExitRejected, "rejected", id + ": command was not accepted by remotewm-core");
    return resp->invoke_command();
}

QJsonObject invokeJson(const std::string& id, const v1::InvokeCommandResponse& r) {
    QJsonObject res;
    for (const auto& [k, v] : r.result())
        res.insert(qs(k), qs(v));
    return QJsonObject{{"command", qs(id)}, {"accepted", r.accepted()}, {"result", res}};
}

// Plain command invocation; with --wait core answers after completion.
R<void> simpleInvoke(Ctx& c, const std::string& id, const std::map<std::string, std::string>& args,
                     const std::string& humanOk) {
    int timeout = 0;
    const bool wait = c.a.has("wait");
    if (wait) {
        REMOTEWM_TRY(t, c.waitTimeoutMs());
        timeout = *t;
    }
    REMOTEWM_TRY(r, invoke(c, id, args, wait, timeout));
    std::string human = humanOk;
    for (const auto& [k, v] : r->result())
        human += "\n  " + k + ": " + v;
    c.emitResult(invokeJson(id, *r), human);
    return {};
}

// ---------------------------------------------------------------- commands

R<void> cmdStatus(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_get_status();
    REMOTEWM_TRY(resp, c.core->call(req, "status"));
    const auto& s = resp->get_status();
    std::ostringstream h;
    h << "core version:        " << s.core_version() << '\n'
      << "uptime:              " << s.uptime_ms() / 1000 << " s\n"
      << "shell attached:      " << yn(s.shell_attached()) << '\n'
      << "endpoints:           " << s.endpoint_count() << '\n'
      << "connected sessions:  " << s.connected_session_count() << '\n'
      << "vault locked:        " << yn(s.vault_locked()) << '\n'
      << "controller locked:   " << yn(s.controller_locked()) << '\n'
      << "shield active:       " << yn(s.shield_active()) << '\n'
      << "active workspace:    " << (idStr(s.active_workspace_id()).empty() ? "-" : idStr(s.active_workspace_id()))
      << '\n'
      << "focused session:     "
      << (idStr(s.focus().session_id()).empty() ? "(controller)" : idStr(s.focus().session_id())) << '\n';
    c.emitResult(toJson(s), h.str());
    return {};
}

const v1::ConnectionProfile* defaultProfile(const v1::Endpoint& e) {
    for (const auto& p : e.profiles())
        if (p.is_default())
            return &p;
    return e.profiles_size() ? &e.profiles(0) : nullptr;
}

R<void> cmdEndpointList(Ctx& c) {
    REMOTEWM_TRY(eps, listEndpoints(c));
    std::vector<std::vector<std::string>> rows;
    for (const auto& e : *eps) {
        const auto* p = defaultProfile(e);
        rows.push_back(
            {e.slot() ? std::to_string(e.slot()) : "", e.alias(), e.display_name(), p ? str(p->protocol()) : "",
             p && !p->host().empty() ? p->host() : (e.addresses_size() ? e.addresses(0) : ""),
             str(e.status().reachability()), std::to_string(e.status().session_ids_size()), shortId(e.id())});
    }
    c.emitResult(jarr(*eps, [](const v1::Endpoint& e) { return QJsonValue(toJson(e)); }),
                 rows.empty() ? "No endpoints configured. Add one with `remotewm endpoint add`.\n"
                              : table({"SLOT", "ALIAS", "NAME", "PROTO", "HOST", "REACH", "SESSIONS", "ID"}, rows));
    return {};
}

R<void> cmdEndpointShow(Ctx& c) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    std::ostringstream h;
    h << "id:          " << idStr(e->id()) << '\n'
      << "name:        " << e->display_name() << '\n'
      << "alias:       " << (e->alias().empty() ? "-" : e->alias()) << '\n'
      << "os:          " << str(e->os_family()) << '\n'
      << "trust zone:  " << (e->trust_zone() == v1::TRUST_ZONE_CUSTOM ? e->trust_zone_name() : str(e->trust_zone()))
      << '\n'
      << "slot:        " << (e->slot() ? std::to_string(e->slot()) : "-") << '\n'
      << "colour:      " << (e->colour().empty() ? "-" : e->colour()) << '\n'
      << "reachable:   " << str(e->status().reachability()) << '\n'
      << "sessions:    " << e->status().session_ids_size() << '\n';
    // ADR 0011: what this endpoint can do without (or with) remotewm-host.
    if (!e->status().tier_label().empty())
        h << "tier:        " << e->status().tier_label() << '\n';
    if (!e->status().seamless_source().empty())
        h << "windows:     "
          << (e->status().seamless_source() == "rail" ? "RemoteApp (RAIL)" : "remotewm-host / seamless agent") << '\n';
    else if (!e->status().seamless_mode().empty() && !e->status().seamless_detail().empty())
        h << "seamless:    " << e->status().seamless_detail() << '\n';
    if (!e->status().tier_upgrade().empty())
        h << "with remotewm-host: " << e->status().tier_upgrade() << '\n';
    // ADR 0013: which transport shows the desktop (native stream or the RDP/VNC fallback) and why.
    h << "stream:      "
      << (e->status().stream_available() ? "available (companion grants scope stream)" : "not available") << '\n';
    // ADR 0014: lock / sign-in screen through the stream (scope unlock) and what the console shows now.
    if (e->status().unlock_available() || !e->status().console_state().empty())
        h << "console:     " << (e->status().console_state().empty() ? "unknown" : e->status().console_state())
          << (e->status().unlock_available() ? " (lock and sign-in screen shown: scope unlock)" : "") << '\n';
    if (!e->status().display_transport().empty())
        h << "display:     " << e->status().display_transport()
          << (e->status().display_transport_detail().empty() ? std::string()
                                                             : " - " + e->status().display_transport_detail())
          << '\n';
    {
        v1::ClientToCore ls;
        ls.mutable_list_sessions();
        if (auto sr = c.core->call(ls, "list sessions"))
            for (const auto& s : sr->list_sessions().sessions()) {
                if (s.endpoint_id() != e->id() || !s.projection_id().empty())
                    continue;
                if (!s.rail_state().empty() && s.rail_state() != "off")
                    h << "remoteapp:   " << s.rail_state()
                      << (s.rail_detail().empty() ? "" : " (" + s.rail_detail() + ")") << '\n';
                if (s.pending_identity_request_id() && !s.peer_identity().fingerprint_sha256().empty())
                    h << "identity awaiting review: " << s.peer_identity().fingerprint_sha256()
                      << "   (remotewm endpoint trust " << e->display_name() << " <fingerprint>)\n";
            }
    }
    if (!e->wake_on_lan().mac_address().empty())
        h << "wake-on-lan: " << e->wake_on_lan().mac_address() << '\n';
    if (e->status().last_error().code() != v1::ERROR_CODE_OK)
        h << "last error:  " << str(e->status().last_error().code()) << ": " << e->status().last_error().message()
          << '\n';
    for (const auto& p : e->profiles())
        h << "profile:     " << p.name() << "  " << str(p.protocol()) << "://" << p.host()
          << (p.port() ? ":" + std::to_string(p.port()) : "") << "  mode=" << str(p.session_mode())
          << (p.username().empty() ? "" : "  user=" + p.username())
          << (p.security().require_encryption() ? "" : "  UNENCRYPTED-ALLOWED") << (p.is_default() ? "  (default)" : "")
          << '\n';
    for (const auto& p : e->profiles())
        for (const auto& ra : p.remote_apps())
            h << "remoteapp:   " << ra.id() << "  " << ra.name() << "  " << ra.program()
              << (ra.args_size() ? "  (+args)" : "") << '\n';
    c.emitResult(toJson(*e), h.str());
    return {};
}

R<unsigned> parseUInt(const ParsedArgs& a, const QString& name, unsigned lo, unsigned hi) {
    bool ok = false;
    const unsigned v = a.opt(name).toUInt(&ok);
    if (!ok || v < lo || v > hi)
        return usageError("--" + name.toStdString() + " expects an integer in " + std::to_string(lo) + ".." +
                          std::to_string(hi));
    return v;
}

// Id of an enrolled companion by its name / address (`remotewm companion list`).
R<std::string> companionIdByName(Ctx& c, const QString& name) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore lr;
    lr.mutable_list_relays();
    REMOTEWM_TRY(relays, c.core->call(lr, "list companions"));
    const std::string want = name.toStdString();
    for (const auto& r : relays->list_relays().relays())
        if (r.name() == want || r.address() == want || r.companion_name() == want || r.companion_id() == want)
            return r.id();
    return bad(kExitNotFound, "not-found",
               "no enrolled companion named '" + want +
                   "'; enrol it first with `remotewm companion enrol <address> --code-stdin` "
                   "(see `remotewm companion list`)");
}

// `remotewm endpoint companion <endpoint> <companion-name|none>`: associate the companion running on the endpoint.
R<void> cmdEndpointCompanion(Ctx& c) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    v1::Endpoint edited = *e;
    if (c.operand(3) == "none") {
        edited.clear_companion_id();
    } else {
        REMOTEWM_TRY(id, companionIdByName(c, c.operand(3)));
        edited.set_companion_id(*id);
    }
    v1::ClientToCore req;
    *req.mutable_upsert_endpoint()->mutable_endpoint() = edited;
    REMOTEWM_TRY(resp, c.core->call(req, "endpoint companion"));
    std::string scopes;
    for (const auto& x : resp->upsert_endpoint().endpoint().status().companion_scopes())
        scopes += (scopes.empty() ? "" : ", ") + x;
    c.emitResult(
        toJson(resp->upsert_endpoint().endpoint()),
        e->display_name() + (c.operand(3) == "none" ? ": companion association removed"
                                                    : ": companion " + c.operand(3).toStdString() +
                                                          " (scopes: " + (scopes.empty() ? "none" : scopes) + ")"));
    return {};
}

R<void> cmdEndpointAdd(Ctx& c) {
    const auto& a = c.a;
    if (!a.options.contains("protocol"))
        return usageError("endpoint add: --protocol rdp|vnc is required");
    if (a.opt("host").isEmpty())
        return usageError("endpoint add: --host is required");
    v1::Endpoint e;
    v1::Protocol proto;
    const QString protoText = a.opt("protocol").toLower();
    if (protoText == "rdp")
        proto = v1::PROTOCOL_RDP;
    else if (protoText == "vnc")
        proto = v1::PROTOCOL_VNC;
    else
        return usageError("endpoint add: --protocol must be rdp or vnc");
    const bool allowUnencrypted = a.has("allow-unencrypted");
    if (allowUnencrypted && proto != v1::PROTOCOL_VNC)
        return usageError(
            "endpoint add: --allow-unencrypted is only valid with --protocol vnc "
            "(VNC over an already trusted tunnel)");

    e.set_display_name(a.opt("name", a.opt("host")).toStdString());
    e.set_alias(a.opt("alias").toStdString());
    e.add_addresses(a.opt("host").toStdString());
    if (a.options.contains("os")) {
        static const QMap<QString, v1::OsFamily> os{{"windows", v1::OS_FAMILY_WINDOWS},
                                                    {"linux", v1::OS_FAMILY_LINUX},
                                                    {"macos", v1::OS_FAMILY_MACOS},
                                                    {"other", v1::OS_FAMILY_OTHER}};
        if (!os.contains(a.opt("os").toLower()))
            return usageError("endpoint add: --os must be windows|linux|macos|other");
        e.set_os_family(os.value(a.opt("os").toLower()));
    }
    if (a.options.contains("trust-zone")) {
        static const QMap<QString, v1::TrustZone> tz{{"personal", v1::TRUST_ZONE_PERSONAL},
                                                     {"work", v1::TRUST_ZONE_WORK},
                                                     {"restricted", v1::TRUST_ZONE_RESTRICTED},
                                                     {"untrusted", v1::TRUST_ZONE_UNTRUSTED}};
        const QString z = a.opt("trust-zone");
        if (z.isEmpty())
            return usageError("endpoint add: --trust-zone must not be empty");
        if (tz.contains(z.toLower()))
            e.set_trust_zone(tz.value(z.toLower()));
        else {
            e.set_trust_zone(v1::TRUST_ZONE_CUSTOM);
            e.set_trust_zone_name(z.toStdString());
        }
    }
    if (a.options.contains("slot")) {
        REMOTEWM_TRY(slot, parseUInt(a, "slot", 1, 9));
        e.set_slot(*slot);
    }
    if (a.options.contains("color")) {
        static const QRegularExpression re("^#[0-9a-fA-F]{6}$");
        if (!re.match(a.opt("color")).hasMatch())
            return usageError("endpoint add: --color expects #rrggbb");
        e.set_colour(a.opt("color").toLower().toStdString());
    }
    if (a.options.contains("mac")) {
        static const QRegularExpression re("^([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}$");
        if (!re.match(a.opt("mac")).hasMatch())
            return usageError("endpoint add: --mac expects aa:bb:cc:dd:ee:ff");
        e.mutable_wake_on_lan()->set_mac_address(a.opt("mac").toLower().replace('-', ':').toStdString());
    }
    const bool wantsRelay = a.options.contains("relay");
    if (wantsRelay && !a.options.contains("mac"))
        return usageError("endpoint add: --relay requires --mac");
    auto* p = e.add_profiles();
    p->set_name("default");
    p->set_is_default(true);
    p->set_protocol(proto);
    p->set_host(a.opt("host").toStdString());
    if (a.options.contains("port")) {
        REMOTEWM_TRY(port, parseUInt(a, "port", 1, 65535));
        p->set_port(*port);
    }
    p->set_username(a.opt("username").toStdString());
    p->set_domain(a.opt("domain").toStdString());
    const QString mode = a.opt("mode", proto == v1::PROTOCOL_RDP ? "session" : "console-mirror").toLower();
    if (mode == "session")
        p->set_session_mode(v1::SESSION_MODE_SESSION);
    else if (mode == "console-mirror")
        p->set_session_mode(v1::SESSION_MODE_CONSOLE_MIRROR);
    else if (mode == "current-session-share")
        p->set_session_mode(v1::SESSION_MODE_CURRENT_SESSION_SHARE);
    else
        return usageError("endpoint add: --mode must be session|console-mirror|current-session-share");
    // Encryption is required unless the user explicitly opted out for VNC on a trusted tunnel.
    p->mutable_security()->set_require_encryption(!allowUnencrypted);
    if (allowUnencrypted) {
        p->mutable_security()->set_allow_legacy_vnc_auth(true);
        // The VNC worker allows non-encrypting auth (VNC auth, Apple auth types 30/33) off loopback only at this
        // level: without it a Mac on the LAN is refused with insecure_transport_refused.
        p->mutable_security()->set_level(v1::SECURITY_LEVEL_ALLOW_UNENCRYPTED);
        (*p->mutable_protocol_options())["allow_unencrypted"] = "true";
    }

    // Clipboard channel (§16): off unless asked; what crosses is still decided by the broker per transfer.
    if (a.options.contains("clipboard")) {
        const QString cb = a.opt("clipboard").toLower();
        v1::ClipboardDirection d = v1::CLIPBOARD_DIRECTION_DISABLED;
        if (cb == "both")
            d = v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
        else if (cb == "to-remote")
            d = v1::CLIPBOARD_DIRECTION_TO_REMOTE;
        else if (cb == "from-remote")
            d = v1::CLIPBOARD_DIRECTION_FROM_REMOTE;
        else if (cb != "off")
            return usageError("endpoint add: --clipboard must be off|to-remote|from-remote|both");
        p->mutable_clipboard_policy()->set_direction(d);
    }

    // Non-secret protocol-specific options: --option key=value[,key=value...]
    // RDP Gateway (UC-110) and file transfer (design 16.6). Secrets are never options: the gateway
    // password is asked for when the gateway requests it (or stored with `remotewm credential set`).
    if (a.options.contains("gateway") || a.options.contains("gateway-username") ||
        a.options.contains("gateway-domain") || a.options.contains("drive")) {
        if (proto != v1::PROTOCOL_RDP)
            return usageError("endpoint add: --gateway / --drive apply to --protocol rdp only");
    }
    if (a.options.contains("gateway")) {
        const QString gw = a.opt("gateway");
        QString host = gw;
        uint port = 443;
        if (gw.startsWith('[')) {
            host = gw.mid(1, gw.indexOf(']') - 1);
            if (gw.contains("]:"))
                port = gw.mid(gw.indexOf("]:") + 2).toUInt();
        } else if (gw.count(':') == 1) {
            host = gw.section(':', 0, 0);
            port = gw.section(':', 1, 1).toUInt();
        }
        if (host.isEmpty() || port == 0 || port > 65535)
            return usageError("endpoint add: --gateway expects host[:port]");
        p->set_gateway_host(host.toStdString());
        p->set_gateway_port(port);
        p->set_gateway_username(a.opt("gateway-username").toStdString());
        p->set_gateway_domain(a.opt("gateway-domain").toStdString());
    } else if (a.options.contains("gateway-username") || a.options.contains("gateway-domain")) {
        return usageError("endpoint add: --gateway-username / --gateway-domain need --gateway host[:port]");
    }
    if (a.options.contains("drive")) {
        const QString driveMode = a.opt("drive").toLower();
        if (driveMode == "ro")
            p->set_drive_redirection(v1::DRIVE_REDIRECTION_MODE_READ_ONLY);
        else if (driveMode == "rw")
            p->set_drive_redirection(v1::DRIVE_REDIRECTION_MODE_READ_WRITE);
        else
            return usageError("endpoint add: --drive expects ro or rw");
    }
    if (a.options.contains("option")) {
        for (const QString& kv : a.opt("option").split(',', Qt::SkipEmptyParts)) {
            const auto eq = kv.indexOf('=');
            if (eq <= 0)
                return usageError("endpoint add: --option expects key=value[,key=value]");
            const QString key = kv.left(eq).trimmed();
            if (key.contains("password", Qt::CaseInsensitive) || key.contains("secret", Qt::CaseInsensitive))
                return usageError(
                    "endpoint add: secrets are never accepted on the command line; use 'remotewm credential set'");
            (*p->mutable_protocol_options())[key.toStdString()] = kv.mid(eq + 1).trimmed().toStdString();
        }
    }

    REMOTEWM_CHECK(c.ensureCore());
    if (wantsRelay) {  // --relay <name>: an enrolled relay (see `remotewm relay list`)
        v1::ClientToCore lr;
        lr.mutable_list_relays();
        const std::string want = a.opt("relay").toStdString();
        bool found = false;
        if (auto relays = c.core->call(lr, "list relays"))
            for (const auto& r : relays->list_relays().relays())
                if (r.name() == want || r.address() == want) {
                    e.mutable_wake_on_lan()->set_relay_id(r.id());
                    found = true;
                }
        // host:port of a relay that is not enrolled yet is kept as an address; core refuses the
        // wake with instructions until `remotewm relay enrol` has pinned that relay.
        if (!found && want.find(':') != std::string::npos)
            e.mutable_wake_on_lan()->set_relay_address(want);
        else if (!found)
            return bad(kExitNotFound, "not-found",
                       "endpoint add: no enrolled relay named '" + want +
                           "'; enrol it first with `remotewm relay enrol <address> "
                           "--name " +
                           want + " --code-stdin` (see `remotewm relay list`)");
    }
    if (a.options.contains("companion")) {  // the companion that runs ON this endpoint (projection, seamless)
        REMOTEWM_TRY(id, companionIdByName(c, a.opt("companion")));
        e.set_companion_id(*id);
    }
    v1::ClientToCore req;
    *req.mutable_upsert_endpoint()->mutable_endpoint() = e;
    REMOTEWM_TRY(resp, c.core->call(req, "endpoint add"));
    const auto& created = resp->upsert_endpoint().endpoint();
    std::string human = "Added endpoint " + created.display_name() + " (" + idStr(created.id()) + ")";
    if (allowUnencrypted)
        human += "\nWARNING: unencrypted VNC allowed for this endpoint; use only over a trusted tunnel.";
    c.emitResult(toJson(created), human);
    return {};
}

R<void> cmdEndpointRemove(Ctx& c) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    v1::ClientToCore req;
    req.mutable_delete_endpoint()->set_id(e->id());
    REMOTEWM_TRY(resp, c.core->call(req, "endpoint remove"));
    c.emitResult(QJsonObject{{"removed", jid(e->id())}}, "Removed endpoint " + e->display_name());
    return {};
}

bool isConnectedState(v1::SessionState s) {
    return s == v1::SESSION_STATE_CONNECTED_FOCUSED || s == v1::SESSION_STATE_CONNECTED_BACKGROUND ||
           s == v1::SESSION_STATE_OUTPUT_SUPPRESSED;
}

enum class WaitFor { Connected, Awake };

// Subscribes, invokes the command, then follows state events until the endpoint reaches
// the wanted state, fails, or the timeout expires.
R<void> invokeAndWait(Ctx& c, const std::string& commandId, const v1::Endpoint& ep, WaitFor goal) {
    REMOTEWM_TRY(timeout, c.waitTimeoutMs());
    {
        v1::ClientToCore sub;
        sub.mutable_subscribe()->set_include_snapshot(true);
        REMOTEWM_TRY(r, c.core->call(sub, "subscribe"));
    }
    REMOTEWM_TRY(inv, invoke(c, commandId, {{"endpoint", idStr(ep.id())}}));
    if (!c.json)
        c.err() << commandId << " accepted; waiting for " << ep.display_name() << "...\n";

    QElapsedTimer t;
    t.start();
    std::string lastState;
    auto done = [&](const std::string& state) -> R<void> {
        c.emitResult(QJsonObject{{"command", qs(commandId)},
                                 {"accepted", true},
                                 {"endpoint_id", jid(ep.id())},
                                 {"state", qs(state)},
                                 {"waited_ms", static_cast<double>(t.elapsed())}},
                     ep.display_name() + ": " + state);
        return {};
    };
    auto sessionOutcome = [&](const v1::Session& s, bool live, bool removed) -> std::optional<R<void>> {
        if (s.endpoint_id() != ep.id())
            return std::nullopt;
        if (!removed && isConnectedState(s.state()))
            return done(goal == WaitFor::Awake ? "reachable" : str(s.state()));
        if (!live)
            return std::nullopt;  // snapshot failures may predate our command
        lastState = str(s.state());
        if (s.state() == v1::SESSION_STATE_AUTH_REQUIRED)
            return bad(kExitRejected, "auth-required",
                       ep.display_name() + ": authentication required (run `remotewm credential set " +
                           (ep.alias().empty() ? idStr(ep.id()) : ep.alias()) + "` or answer the prompt in the shell)");
        if (s.state() == v1::SESSION_STATE_IDENTITY_BLOCKED)
            return bad(kExitRejected, "identity-blocked",
                       ep.display_name() + ": server identity changed or is untrusted; review it in the shell");
        if ((removed || s.state() == v1::SESSION_STATE_OFFLINE) && s.last_error().code() != v1::ERROR_CODE_OK)
            return std::unexpected(fromProtoError(s.last_error(), ep.display_name()));
        return std::nullopt;
    };
    auto endpointOutcome = [&](const v1::Endpoint& e, bool live) -> std::optional<R<void>> {
        if (e.id() != ep.id())
            return std::nullopt;
        if (goal == WaitFor::Awake) {
            if (e.status().reachability() == v1::REACHABILITY_REACHABLE)
                return done("reachable");
            if (live && e.status().reachability() == v1::REACHABILITY_OFFLINE &&
                e.status().last_error().code() != v1::ERROR_CODE_OK)
                return std::unexpected(fromProtoError(e.status().last_error(), ep.display_name()));
        }
        return std::nullopt;
    };

    for (;;) {
        const int left = *timeout - static_cast<int>(t.elapsed());
        if (left <= 0)
            break;
        REMOTEWM_TRY(ev, c.core->nextEvent(left));
        if (!ev->has_value())
            break;
        const auto& e = **ev;
        std::optional<R<void>> outcome;
        if (e.has_snapshot()) {
            for (const auto& s : e.snapshot().sessions())
                if (!outcome)
                    outcome = sessionOutcome(s, false, false);
            for (const auto& x : e.snapshot().endpoints())
                if (!outcome)
                    outcome = endpointOutcome(x, false);
        } else if (e.has_session_changed()) {
            outcome = sessionOutcome(e.session_changed().session(), true, e.session_changed().removed());
        } else if (e.has_endpoint_changed() && !e.endpoint_changed().removed()) {
            outcome = endpointOutcome(e.endpoint_changed().endpoint(), true);
        }
        if (outcome)
            return *outcome;
    }
    return bad(kExitTimeout, "timeout",
               commandId + ": timed out after " + std::to_string(*timeout / 1000) + " s waiting for " +
                   ep.display_name() + (lastState.empty() ? "" : " (last state: " + lastState + ")"));
}

R<void> cmdEndpointAction(Ctx& c, const std::string& commandId, const std::string& verbPast, bool waitable,
                          WaitFor goal = WaitFor::Connected) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    if (waitable && c.a.has("wait"))
        return invokeAndWait(c, commandId, *e, goal);
    return simpleInvoke(c, commandId, {{"endpoint", idStr(e->id())}}, verbPast + " " + e->display_name());
}

R<void> cmdEndpointFocus(Ctx& c) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    if (e->slot() >= 1 && e->slot() <= 9)
        return simpleInvoke(c, "tile.focus.slot", {{"slot", std::to_string(e->slot())}},
                            "Focus requested for " + e->display_name());
    return simpleInvoke(c, "tile.focus.endpoint", {{"endpoint", idStr(e->id())}},
                        "Focus requested for " + e->display_name());
}

R<std::vector<v1::VirtualDesktop>> listDesktops(Ctx& c, const v1::Endpoint& e, bool refresh,
                                                v1::VirtualDesktopCapabilities* caps = nullptr,
                                                v1::EndpointVirtualDesktops* summary = nullptr) {
    v1::ClientToCore req;
    req.mutable_list_virtual_desktops()->set_endpoint_id(e.id());
    req.mutable_list_virtual_desktops()->set_refresh(refresh);
    REMOTEWM_TRY(resp, c.core->call(req, "list virtual desktops", 30000));
    const auto& r = resp->list_virtual_desktops();
    if (caps)
        *caps = r.capabilities();
    if (summary && r.endpoints_size() > 0)
        *summary = r.endpoints(0);
    return std::vector<v1::VirtualDesktop>(r.desktops().begin(), r.desktops().end());
}

R<void> cmdEndpointDesktops(Ctx& c) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    v1::VirtualDesktopCapabilities caps;
    v1::EndpointVirtualDesktops sum;
    REMOTEWM_TRY(ds, listDesktops(c, *e, c.a.has("refresh"), &caps, &sum));
    if (!caps.enumerate() && ds->empty()) {
        std::string why = sum.unsupported_reason();
        if (why.empty() && sum.enumerate_permission() == "required")
            why = "permission required: the companion did not grant vdesktop.enumerate to this controller";
        if (why.empty() && sum.error().code() != v1::ERROR_CODE_OK)
            why = sum.error().message();
        return bad(kExitUnsupported, "unsupported",
                   e->display_name() + ": this endpoint cannot enumerate virtual desktops" +
                       (!why.empty()                ? " (" + why + ")"
                        : caps.requires_companion() ? " (a companion is required)"
                                                    : ""));
    }
    std::vector<std::vector<std::string>> rows;
    for (const auto& d : *ds)
        rows.push_back({idStr(d.id()), d.display_name(), d.provider(),
                        d.mode_label().empty() ? str(d.mode()) : d.mode_label(), yn(d.active()),
                        yn(d.changes_physical_console()), d.permission_state()});
    QJsonObject j{{"endpoint_id", jid(e->id())},
                  {"provider", qs(sum.provider())},
                  {"from_cache", sum.from_cache()},
                  {"observed_unix_ms", static_cast<double>(sum.observed_unix_ms())},
                  {"permissions", QJsonObject{{"enumerate", qs(sum.enumerate_permission())},
                                              {"project", qs(sum.project_permission())},
                                              {"manage", qs(sum.manage_permission())}}},
                  {"error", jerr(sum.error())},
                  {"capabilities", QJsonObject{{"enumerate", caps.enumerate()},
                                               {"multiple_simultaneous", caps.multiple_simultaneous()},
                                               {"requires_companion", caps.requires_companion()},
                                               {"changes_physical_console", caps.changes_physical_console()},
                                               {"input_isolation", caps.input_isolation()}}},
                  {"desktops", jarr(*ds, [](const v1::VirtualDesktop& d) { return QJsonValue(toJson(d)); })}};
    c.emitResult(
        j, rows.empty()
               ? "No virtual desktops reported.\n"
               : table({"DESKTOP-ID", "NAME", "PROVIDER", "MODE", "ACTIVE", "MOVES-CONSOLE", "PERMISSION"}, rows));
    return {};
}

R<std::vector<v1::Projection>> listProjections(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_list_projections();
    REMOTEWM_TRY(resp, c.core->call(req, "list projections"));
    return std::vector<v1::Projection>(resp->list_projections().projections().begin(),
                                       resp->list_projections().projections().end());
}

R<void> cmdProjectionList(Ctx& c) {
    REMOTEWM_TRY(ps, listProjections(c));
    std::vector<std::vector<std::string>> rows;
    for (const auto& p : *ps)
        rows.push_back({p.alias(), str(p.state()), str(p.negotiated_mode()), shortId(p.endpoint_id()),
                        p.source_name().empty() ? p.provider_id() : p.source_name(), shortId(p.id()),
                        p.state_detail()});
    c.emitResult(jarr(*ps, [](const v1::Projection& p) { return QJsonValue(toJson(p)); }),
                 rows.empty() ? "No projections.\n"
                              : table({"ALIAS", "STATE", "MODE", "ENDPOINT", "DESKTOP", "ID", "DETAIL"}, rows));
    return {};
}

// `remotewm projection publish <endpoint> <desktop> [--name alias] [--size WxH] [--view-only] [--confirm] [--wait]`
// or `remotewm projection publish <projection>` to start an already defined projection again.
// Core re-enumerates and re-proves the source before anything is started (design 5.15, 8.13).
R<void> cmdProjectionPublish(Ctx& c) {
    std::map<std::string, std::string> args;
    if (c.operand(3).isEmpty()) {  // restart by projection reference
        REMOTEWM_TRY(ps, listProjections(c));
        std::vector<RefCandidate> cands;
        for (const auto& p : *ps)
            cands.push_back({p.id(), p.alias(), "", 0});
        REMOTEWM_TRY(p, pick(*ps, cands, c.operand(2), "projection"));
        args["projection"] = idStr(p->id());
    } else {
        REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
        REMOTEWM_TRY(ds, listDesktops(c, *e, true));
        // Bind by provider id / name / UUID only; never by ordinal (design 8.13).
        std::vector<RefCandidate> cands;
        for (const auto& d : *ds)
            cands.push_back({d.id(), d.provider_id(), d.display_name(), 0});
        REMOTEWM_TRY(d, pick(*ds, cands, c.operand(3), "virtual desktop"));
        args["endpoint"] = idStr(e->id());
        args["desktop"] = idStr(d->id());
        if (c.a.options.contains("name"))
            args["alias"] = c.a.opt("name").toStdString();
        if (c.a.has("view-only"))
            args["view_only"] = "true";
        if (c.a.options.contains("size")) {
            const QStringList wh = c.a.opt("size").toLower().split('x');
            if (wh.size() != 2 || wh[0].toUInt() == 0 || wh[1].toUInt() == 0)
                return usageError("projection publish: --size expects <width>x<height>");
            args["width"] = wh[0].toStdString();
            args["height"] = wh[1].toStdString();
        }
        if (d->changes_physical_console() && !c.a.has("confirm"))
            return bad(kExitRejected, "confirmation-required",
                       "projection publish: '" + d->display_name() +
                           "' is active-only: publishing it changes what the endpoint's "
                           "physical console shows. Repeat with --confirm to accept that.");
    }
    if (c.a.has("confirm"))
        args["confirm"] = "true";
    REMOTEWM_TRY(r, invoke(c, "projection.publish", args));
    const std::string id = r->result().count("projection") ? r->result().at("projection") : std::string();
    if (!c.a.has("wait")) {
        std::string human = "Publishing projection";
        for (const auto& [k, v] : r->result())
            human += "\n  " + k + ": " + v;
        c.emitResult(invokeJson("projection.publish", *r), human);
        return {};
    }
    REMOTEWM_TRY(timeout, c.waitTimeoutMs());
    QElapsedTimer t;
    t.start();
    std::string last;
    while (t.elapsed() < *timeout) {
        REMOTEWM_TRY(ps, listProjections(c));
        for (const auto& p : *ps) {
            if (idStr(p.id()) != id)
                continue;
            last = str(p.state()) + (p.state_detail().empty() ? "" : ": " + p.state_detail());
            if (p.state() == v1::PROJECTION_STATE_LIVE) {
                c.emitResult(toJson(p), "Projection " + p.alias() + " is live (" + str(p.negotiated_mode()) +
                                            ", session " + idStr(p.session_id()) + ")");
                return {};
            }
            if (p.state() != v1::PROJECTION_STATE_STARTING)
                return bad(p.state() == v1::PROJECTION_STATE_PERMISSION_REQUIRED ? kExitRejected : kExitFailure,
                           "projection-not-live",
                           "projection publish: " + p.alias() + " did not go live (" + last + ")" +
                               (p.last_error().message().empty() ? "" : ": " + p.last_error().message()));
        }
        QThread::msleep(150);
    }
    return bad(kExitTimeout, "timeout",
               "projection publish: timed out waiting for the projection to go live (last: " + last + ")");
}

R<void> cmdProjectionAction(Ctx& c, const std::string& commandId, const std::string& verb) {
    REMOTEWM_TRY(ps, listProjections(c));
    std::vector<RefCandidate> cands;
    for (const auto& p : *ps)
        cands.push_back({p.id(), p.alias(), "", 0});
    REMOTEWM_TRY(p, pick(*ps, cands, c.operand(2), "projection"));
    std::map<std::string, std::string> args{{"projection", idStr(p->id())}};
    if (commandId == "projection.stop" && c.a.has("destroy")) {
        // Destroying the virtual output ends the applications on it: never implied by a stop.
        if (!c.a.has("confirm"))
            return bad(kExitRejected, "confirmation-required",
                       "projection stop --destroy also destroys the virtual output and ends its applications; repeat "
                       "with --confirm");
        args["destroy"] = "true";
        args["confirm"] = "true";
    }
    return simpleInvoke(c, commandId, args, verb + " projection " + p->alias());
}

R<void> cmdProjectionRemove(Ctx& c) {
    REMOTEWM_TRY(ps, listProjections(c));
    std::vector<RefCandidate> cands;
    for (const auto& p : *ps)
        cands.push_back({p.id(), p.alias(), "", 0});
    REMOTEWM_TRY(p, pick(*ps, cands, c.operand(2), "projection"));
    v1::ClientToCore req;
    req.mutable_delete_projection()->set_id(p->id());
    REMOTEWM_TRY(resp, c.core->call(req, "projection remove"));
    c.emitResult(QJsonObject{{"removed", jid(p->id())}},
                 "Removed projection " + p->alias() + " (the endpoint desktop is untouched)");
    return {};
}

R<std::vector<v1::Workspace>> listWorkspaces(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_list_workspaces();
    REMOTEWM_TRY(resp, c.core->call(req, "list workspaces"));
    return std::vector<v1::Workspace>(resp->list_workspaces().workspaces().begin(),
                                      resp->list_workspaces().workspaces().end());
}
R<v1::Workspace> resolveWorkspace(Ctx& c, const QString& ref) {
    REMOTEWM_TRY(ws, listWorkspaces(c));
    std::vector<RefCandidate> cands;
    for (const auto& w : *ws)
        cands.push_back({w.id(), "", w.name(), w.slot()});
    return pick(*ws, cands, ref, "workspace");
}

R<void> cmdWorkspaceList(Ctx& c) {
    REMOTEWM_TRY(ws, listWorkspaces(c));
    std::vector<std::vector<std::string>> rows;
    for (const auto& w : *ws)
        rows.push_back({w.slot() ? std::to_string(w.slot()) : "", w.name(), w.active() ? "*" : "",
                        std::to_string(w.tiles_size()), std::to_string(w.zones_size()), shortId(w.id())});
    c.emitResult(jarr(*ws, [](const v1::Workspace& w) { return QJsonValue(toJson(w)); }),
                 rows.empty() ? "No workspaces.\n" : table({"SLOT", "NAME", "ACTIVE", "TILES", "ZONES", "ID"}, rows));
    return {};
}

R<void> cmdWorkspaceActivate(Ctx& c) {
    REMOTEWM_TRY(w, resolveWorkspace(c, c.operand(2)));
    return simpleInvoke(c, "workspace.activate", {{"name", w->name()}}, "Activating workspace " + w->name());
}

R<void> writeFile(const QString& path, const std::string& data, bool binary = false) {
    std::ofstream f(path.toStdString(), binary ? std::ios::binary | std::ios::trunc : std::ios::trunc);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    f.close();
    if (!f)
        return bad(kExitFailure, "io-error", "cannot write " + path.toStdString());
    return {};
}

R<void> cmdWorkspaceExport(Ctx& c) {
    REMOTEWM_TRY(w, resolveWorkspace(c, c.operand(2)));
    v1::ClientToCore req;
    req.mutable_export_data()->set_workspace_id(w->id());
    req.mutable_export_data()->set_include_endpoints(c.a.has("include-endpoints"));
    REMOTEWM_TRY(resp, c.core->call(req, "workspace export", 15000));
    const std::string& json = resp->export_data().json();
    const QString outPath = c.a.opt("output");
    if (outPath.isEmpty() || outPath == "-") {
        c.out() << json << (json.empty() || json.back() != '\n' ? "\n" : "");
        return {};
    }
    REMOTEWM_CHECK(writeFile(outPath, json));
    c.emitResult(
        QJsonObject{{"workspace_id", jid(w->id())}, {"output", outPath}, {"bytes", static_cast<double>(json.size())}},
        "Exported workspace " + w->name() + " to " + outPath.toStdString());
    return {};
}

R<void> cmdTopologyList(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_list_topologies();
    REMOTEWM_TRY(resp, c.core->call(req, "list topologies"));
    const auto& ts = resp->list_topologies().topologies();
    std::vector<std::vector<std::string>> rows;
    for (const auto& t : ts) {
        std::string displays;
        for (const auto& d : t.topology().displays())
            displays += (displays.empty() ? "" : ", ") + (d.name().empty() ? d.key() : d.name()) + " " +
                        std::to_string(d.geometry().width()) + "x" + std::to_string(d.geometry().height());
        rows.push_back(
            {t.name(), t.active() ? "*" : "", std::to_string(t.topology().displays_size()), displays, shortId(t.id())});
    }
    c.emitResult(
        jarr(ts, [](const v1::TopologyProfile& t) { return QJsonValue(toJson(t)); }),
        rows.empty() ? "No topology profiles.\n" : table({"NAME", "ACTIVE", "DISPLAYS", "LAYOUT", "ID"}, rows));
    return {};
}

// Static mirror of the §23.4 / §12.2 command ids (core_api has no registry listing call).
const std::vector<std::pair<const char*, const char*>>& knownCommands() {
    static const std::vector<std::pair<const char*, const char*>> k{
        {"workspace.activate", "slot=<1-9> | name=<workspace>"},
        {"workspace.overview", ""},
        {"workspace.edit.toggle", ""},
        {"workspace.layout.save", ""},
        {"tile.focus.slot", "slot=<1-9>"},
        {"tile.focus.direction", "direction=left|down|up|right"},
        {"tile.focus.previous", ""},
        {"tile.focus.cycle_recent", ""},
        {"tile.focus.clear", ""},
        {"tile.zoom.toggle", ""},
        {"tile.peek", ""},
        {"tile.move", "direction=... zone=..."},
        {"tile.swap.direction", "direction=..."},
        {"tile.resize", "direction=..."},
        {"tile.pip.toggle", ""},
        {"tile.fit.toggle", ""},
        {"session.wake", "endpoint=<id>"},
        {"session.connect", "endpoint=<id>"},
        {"session.reconnect", "endpoint=<id>"},
        {"session.disconnect", "endpoint=<id>"},
        {"session.inspect", ""},
        {"session.output.toggle", ""},
        {"session.persistence.toggle", ""},
        {"session.special_key.send", "key=ctrl_alt_del|print_screen|super|alt_tab|ctrl_alt_backspace"},
        {"projection.inspect", ""},
        {"audio.follow_focus", ""},
        {"audio.pin.toggle", "[endpoint=<ref>]"},
        {"audio.mute_all", "[state=on|off|toggle]"},
        {"audio.mix.toggle", "[endpoint=<ref>]"},
        {"audio.status", ""},
        {"session.end_of_day", "[mode=keep|disconnect_all|disconnect_sensitive]"},
        {"policy.get", ""},
        {"policy.set", "key=<k> value=<v>"},
        {"clipboard.confirm", "request=<id> allow=true|false"},
        {"topology.activate", "name=<profile> | id=<uuid>"},
        {"clipboard.history", ""},
        {"clipboard.paste", ""},
        {"clipboard.clear", ""},
        {"file.transfer", ""},
        {"palette.show", ""},
        {"input.capture.escape", ""},
        {"security.input.release", ""},
        {"security.shield", ""},
        {"endpoint.power.logout", "endpoint=<id>"},
        {"endpoint.power.lock", "endpoint=<id>"},
        {"endpoint.power.sleep", "endpoint=<id>"},
        {"endpoint.power.restart", "endpoint=<id>"},
        {"endpoint.power.shutdown", "endpoint=<id>"}};
    return k;
}

R<void> cmdCommandList(Ctx& c) {
    std::vector<std::vector<std::string>> rows;
    QJsonArray arr;
    for (const auto& [id, args] : knownCommands()) {
        rows.push_back({id, args});
        arr.append(QJsonObject{{"id", id}, {"args", args}});
    }
    c.emitResult(arr, table({"COMMAND", "ARGUMENTS"}, rows));
    return {};
}

R<void> cmdCommandInvoke(Ctx& c) {
    const std::string id = c.operand(2).toStdString();
    std::map<std::string, std::string> args;
    for (int i = 3; i < c.a.positionals.size(); ++i) {
        const QString kv = c.a.positionals[i];
        const auto eq = kv.indexOf('=');
        if (eq <= 0)
            return usageError("command invoke: arguments must be key=value, got '" + kv.toStdString() + "'");
        const QString key = kv.left(eq).toLower();
        if (key.contains("password") || key.contains("secret") || key.contains("passphrase"))
            return usageError("secrets are never accepted on the command line; use `remotewm credential set`");
        args[kv.left(eq).toStdString()] = kv.mid(eq + 1).toStdString();
    }
    return simpleInvoke(c, id, args, id + " accepted");
}

void wipe(std::string& s) {
    volatile char* p = s.data();
    for (std::size_t i = 0; i < s.size(); ++i)
        p[i] = 0;
    s.clear();
}

R<void> cmdCredentialSet(Ctx& c) {
    // Validate the secret source before talking to core or reading anything.
    const bool fromStdin = c.a.has("password-stdin");
    const bool tty = c.io.stdinIsTty ? c.io.stdinIsTty() : false;
    if (!fromStdin && !tty)
        return usageError(
            "credential set: stdin is not a terminal; pass --password-stdin to read the secret from "
            "stdin explicitly (secrets are never accepted as arguments)");
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    const auto* profile = defaultProfile(*e);

    v1::ClientToCore list;
    list.mutable_list_credentials();
    REMOTEWM_TRY(creds, c.core->call(list, "list credentials"));

    v1::ClientToCore req;
    auto* set = req.mutable_set_credential();
    auto* info = set->mutable_credential();
    const std::string name = c.a.opt("name", qs(e->alias().empty() ? e->display_name() : e->alias())).toStdString();
    for (const auto& existing : creds->list_credentials().credentials()) {
        const bool linked = profile && !profile->credential_id().empty() && existing.id() == profile->credential_id();
        if (linked || (!profile && existing.name() == name))
            *info = existing;  // update in place
    }
    info->set_name(name);
    if (c.a.options.contains("username"))
        info->set_username(c.a.opt("username").toStdString());
    else if (info->username().empty() && profile)
        info->set_username(profile->username());
    if (c.a.options.contains("domain"))
        info->set_domain(c.a.opt("domain").toStdString());
    else if (info->domain().empty() && profile)
        info->set_domain(profile->domain());
    const QString kind = c.a.opt("kind").toLower();
    if (kind.isEmpty())
        info->set_kind(profile && profile->protocol() == v1::PROTOCOL_VNC ? v1::CREDENTIAL_KIND_VNC_PASSWORD
                                                                          : v1::CREDENTIAL_KIND_PASSWORD);
    else if (kind == "password")
        info->set_kind(v1::CREDENTIAL_KIND_PASSWORD);
    else if (kind == "vnc-password")
        info->set_kind(v1::CREDENTIAL_KIND_VNC_PASSWORD);
    else if (kind == "gateway-password")
        info->set_kind(v1::CREDENTIAL_KIND_GATEWAY_PASSWORD);
    else
        return usageError("credential set: --kind must be password|vnc-password|gateway-password");
    bool allowed = false;
    for (const auto& id : info->allowed_endpoint_ids())
        allowed = allowed || id == e->id();
    if (!allowed)
        info->add_allowed_endpoint_ids(e->id());

    std::string secret;
    if (fromStdin) {
        std::getline(*c.io.in, secret);
        if (!secret.empty() && secret.back() == '\r')
            secret.pop_back();
    } else {
        if (!c.io.promptSecret)
            return bad(kExitFailure, "no-tty", "credential set: no secure prompt available");
        auto s = c.io.promptSecret("Password for " + (info->username().empty() ? name : info->username()) + " on " +
                                   e->display_name() + ": ");
        if (!s)
            return bad(kExitFailure, "no-tty", "credential set: " + s.error().message);
        secret = std::move(*s);
    }
    if (secret.empty())
        return usageError("credential set: empty secret refused");
    set->mutable_secret()->set_secret(secret);
    set->mutable_secret()->set_sensitive(true);
    set->set_remember(true);
    wipe(secret);
    auto resp = c.core->call(req, "credential set");
    wipe(*set->mutable_secret()->mutable_secret());
    if (!resp)
        return std::unexpected(resp.error());
    const auto& stored = resp->set_credential().credential();

    // Link the credential reference to the endpoint's default profile when needed.
    bool linked = profile && profile->credential_id() == stored.id();
    if (profile && !linked && !stored.id().empty()) {
        v1::ClientToCore up;
        auto* ep = up.mutable_upsert_endpoint()->mutable_endpoint();
        *ep = *e;
        for (auto& p : *ep->mutable_profiles())
            if (p.id() == profile->id())
                p.set_credential_id(stored.id());
        REMOTEWM_TRY(r, c.core->call(up, "link credential"));
        linked = true;
    }
    c.emitResult(QJsonObject{{"credential", toJson(stored)}, {"endpoint_id", jid(e->id())}, {"linked", linked}},
                 "Stored credential " + stored.name() + " for " + e->display_name());
    return {};
}

QJsonObject toJson(const v1::RelayInfo& r) {
    return QJsonObject{{"id", jid(r.id())},
                       {"name", qs(r.name())},
                       {"address", qs(r.address())},
                       {"fingerprint_sha256", qs(r.fingerprint_sha256())},
                       {"companion_id", qs(r.companion_id())},
                       {"companion_name", qs(r.companion_name())},
                       {"scopes", jarr(r.scopes(), [](const std::string& x) { return QJsonValue(qs(x)); })},
                       {"enrolled_unix_ms", static_cast<double>(r.enrolled_unix_ms())}};
}

// `remotewm relay enrol <address> --code-stdin [--name n]`: the one-time code printed by
// `remotewm-companion enrol-code` is read from stdin (or a no-echo prompt), never from argv.
R<void> cmdRelayEnrol(Ctx& c) {
    const bool fromStdin = c.a.has("code-stdin");
    const bool tty = c.io.stdinIsTty ? c.io.stdinIsTty() : false;
    if (!fromStdin && !tty)
        return usageError(
            "relay enrol: stdin is not a terminal; pass --code-stdin to read the enrolment code from stdin "
            "explicitly (codes are never accepted as arguments)");
    const QString address = c.operand(2);
    QString name = c.a.opt("name");
    if (name.isEmpty())
        name = address.startsWith('[') ? address : address.section(':', 0, 0);
    // --scopes: what the caller expects the code to grant (the companion decides; a shortfall is reported).
    const QStringList expectScopes = c.a.opt("scopes").split(',', Qt::SkipEmptyParts);
    std::string code;
    if (fromStdin) {
        std::getline(*c.io.in, code);
        while (!code.empty() && (code.back() == '\r' || code.back() == ' '))
            code.pop_back();
    } else {
        if (!c.io.promptSecret)
            return bad(kExitFailure, "no-tty", "relay enrol: no secure prompt available");
        auto s = c.io.promptSecret("Enrolment code for " + address.toStdString() + ": ");
        if (!s)
            return bad(kExitFailure, "no-tty", "relay enrol: " + s.error().message);
        code = std::move(*s);
    }
    if (code.empty())
        return usageError("relay enrol: empty enrolment code refused");
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    auto* en = req.mutable_relay_enrol();
    en->set_name(name.toStdString());
    en->set_address(address.toStdString());
    en->mutable_code()->set_secret(code);
    en->mutable_code()->set_sensitive(true);
    for (const QString& sc : expectScopes)
        en->add_scopes(sc.trimmed().toStdString());
    wipe(code);
    REMOTEWM_TRY(t, c.waitTimeoutMs());
    en->set_timeout_ms(static_cast<std::uint32_t>(std::min(*t, 60000)));
    auto resp = c.core->call(req, "relay enrol", *t + 5000);
    wipe(*en->mutable_code()->mutable_secret());
    if (!resp)
        return std::unexpected(resp.error());
    const auto& r = resp->relay_enrol().relay();
    std::string scopes, missing;
    for (const auto& x : r.scopes())
        scopes += (scopes.empty() ? "" : ", ") + x;
    for (const auto& x : resp->relay_enrol().missing_scopes())
        missing += (missing.empty() ? "" : ", ") + x;
    QJsonObject j = toJson(r);
    j.insert("missing_scopes",
             jarr(resp->relay_enrol().missing_scopes(), [](const std::string& x) { return QJsonValue(qs(x)); }));
    const bool companion = c.operand(0) == "companion";
    std::string human = std::string("Enrolled ") + (companion ? "companion " : "relay ") + r.name() + " at " +
                        r.address() + "\n  pinned fingerprint: " + r.fingerprint_sha256() +
                        "\n  granted scopes: " + (scopes.empty() ? "(none)" : scopes);
    if (!missing.empty())
        human += "\n  WARNING: not granted by this enrolment code: " + missing;
    if (companion)
        human += "\nAssociate it with its endpoint: remotewm endpoint add ... --companion " + r.name() +
                 "  (or: remotewm endpoint companion <endpoint> " + r.name() + ")";
    else
        human += (scopes.find("relay.wake") == std::string::npos
                      ? "\n  NOTE: relay.wake was not granted; this relay cannot wake endpoints for this controller."
                      : "") +
                 std::string("\nUse it with: remotewm endpoint add ... --mac <mac> --relay ") + r.name();
    c.emitResult(j, human);
    if (!missing.empty())
        return bad(kExitRejected, "scopes-missing", "enrolled, but the code did not grant: " + missing);
    return {};
}

R<void> cmdRelayList(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_list_relays();
    REMOTEWM_TRY(resp, c.core->call(req, "list relays"));
    const auto& rs = resp->list_relays().relays();
    std::vector<std::vector<std::string>> rows;
    for (const auto& r : rs) {
        std::string scopes;
        for (const auto& x : r.scopes())
            scopes += (scopes.empty() ? "" : ",") + x;
        rows.push_back({r.name(), r.address(), scopes, r.fingerprint_sha256().substr(0, 16), shortId(r.id())});
    }
    c.emitResult(
        QJsonObject{{"relays", jarr(rs, [](const v1::RelayInfo& r) { return QJsonValue(toJson(r)); })},
                    {"controller_fingerprint_sha256", qs(resp->list_relays().controller_fingerprint_sha256())}},
        rows.empty() ? "No relays enrolled. Create a code on the relay with `remotewm-companion enrol-code --scopes "
                       "health,relay.wake`, then run `remotewm relay enrol <address> --code-stdin`.\n"
                     : table({"NAME", "ADDRESS", "SCOPES", "FINGERPRINT", "ID"}, rows));
    return {};
}

R<void> cmdRelayRemove(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_delete_relay()->set_name(c.operand(2).toStdString());
    REMOTEWM_TRY(resp, c.core->call(req, "relay remove"));
    c.emitResult(QJsonObject{{"removed", c.operand(2)}}, "Removed relay " + c.operand(2).toStdString());
    return {};
}

QJsonObject eventJson(const v1::StateEvent& e, std::string* human) {
    QJsonObject j{{"sequence", static_cast<double>(e.sequence())}};
    auto set = [&](const char* type, const QJsonObject& body, const std::string& text) {
        j.insert("type", type);
        j.insert("data", body);
        *human = std::string(type) + "  " + text;
    };
    if (e.has_snapshot()) {
        const auto& s = e.snapshot();
        set("snapshot",
            QJsonObject{
                {"status", toJson(s.status())},
                {"endpoints", jarr(s.endpoints(), [](const v1::Endpoint& x) { return QJsonValue(toJson(x)); })},
                {"sessions", jarr(s.sessions(), [](const v1::Session& x) { return QJsonValue(toJson(x)); })},
                {"workspaces", jarr(s.workspaces(), [](const v1::Workspace& x) { return QJsonValue(toJson(x)); })},
                {"projections", jarr(s.projections(), [](const v1::Projection& x) { return QJsonValue(toJson(x)); })}},
            std::to_string(s.endpoints_size()) + " endpoints, " + std::to_string(s.sessions_size()) + " sessions, " +
                std::to_string(s.workspaces_size()) + " workspaces");
    } else if (e.has_endpoint_changed()) {
        const auto& x = e.endpoint_changed();
        auto b = toJson(x.endpoint());
        b.insert("removed", x.removed());
        set("endpoint", b,
            x.endpoint().display_name() + (x.removed() ? " removed" : " " + str(x.endpoint().status().reachability())));
    } else if (e.has_session_changed()) {
        const auto& x = e.session_changed();
        auto b = toJson(x.session());
        b.insert("removed", x.removed());
        set("session", b,
            "endpoint " + shortId(x.session().endpoint_id()) + " " +
                (x.removed() ? "removed" : str(x.session().state())) +
                (x.session().last_error().code() != v1::ERROR_CODE_OK ? " (" + x.session().last_error().message() + ")"
                                                                      : ""));
    } else if (e.has_workspace_changed()) {
        const auto& x = e.workspace_changed();
        auto b = toJson(x.workspace());
        b.insert("removed", x.removed());
        b.insert("activated", x.activated());
        set("workspace", b,
            x.workspace().name() + (x.removed()     ? " removed"
                                    : x.activated() ? " activated"
                                                    : " changed"));
    } else if (e.has_topology_changed()) {
        auto b = toJson(e.topology_changed().topology());
        b.insert("removed", e.topology_changed().removed());
        set("topology", b, e.topology_changed().topology().name());
    } else if (e.has_focus_changed()) {
        const auto& f = e.focus_changed().focus();
        set("focus", toJson(f), idStr(f.session_id()).empty() ? "controller" : "session " + shortId(f.session_id()));
    } else if (e.has_shield_changed()) {
        const auto& s = e.shield_changed();
        set("shield",
            QJsonObject{{"shield_active", s.shield_active()},
                        {"controller_locked", s.controller_locked()},
                        {"vault_locked", s.vault_locked()}},
            std::string("shield ") + (s.shield_active() ? "on" : "off"));
    } else if (e.has_projection_changed()) {
        auto b = toJson(e.projection_changed().projection());
        b.insert("removed", e.projection_changed().removed());
        set("projection", b,
            e.projection_changed().projection().alias() + " " + str(e.projection_changed().projection().state()));
    } else if (e.has_audit()) {
        set("audit", toJson(e.audit()), e.audit().category() + "/" + e.audit().action() + " " + e.audit().detail());
    } else if (e.has_notification()) {
        const auto& n = e.notification();
        set("notification",
            QJsonObject{{"severity", qs(n.severity())}, {"text", qs(n.text())}, {"endpoint_id", jid(n.endpoint_id())}},
            n.severity() + ": " + n.text());
    } else if (e.has_host_stats_changed()) {
        const auto& h = e.host_stats_changed().host();
        set("host-stats",
            QJsonObject{{"endpoint_id", jid(h.endpoint_id())},
                        {"online", h.online()},
                        {"hostname", qs(h.hostname())},
                        {"load1", h.load1()},
                        {"cpu_percent", h.cpu_percent()},
                        {"mem_total", static_cast<double>(h.mem_total())},
                        {"mem_available", static_cast<double>(h.mem_available())},
                        {"windows", static_cast<int>(h.windows())}},
            "endpoint " + shortId(h.endpoint_id()) +
                (h.online() ? " load " + std::to_string(h.load1()).substr(0, 4) : " no stats"));
    } else if (e.has_presence_changed()) {
        const auto& p = e.presence_changed().presence();
        std::string names;
        QJsonArray clients;
        for (const auto& cl : p.clients()) {
            names += (names.empty() ? "" : ", ") + cl.name() + (cl.self() ? " (this client)" : "");
            clients.push_back(QJsonObject{{"id", qs(cl.id())},
                                          {"name", qs(cl.name())},
                                          {"color", qs(cl.color())},
                                          {"input", cl.input()},
                                          {"self", cl.self()}});
        }
        set("presence", QJsonObject{{"endpoint_id", jid(p.endpoint_id())}, {"clients", clients}},
            "endpoint " + shortId(p.endpoint_id()) + ": " + (names.empty() ? "nobody" : names));
    } else if (e.has_client_identity_changed()) {
        const auto& ci = e.client_identity_changed();
        set("client-identity", QJsonObject{{"id", qs(ci.id())}, {"name", qs(ci.name())}, {"color", qs(ci.color())}},
            ci.name() + " " + ci.color());
    } else if (e.has_window_placements_changed()) {
        set("window-placements", QJsonObject{}, "placement history changed");
    } else if (e.has_credential_prompt_requested()) {
        set("credential-prompt",
            QJsonObject{{"endpoint_id", jid(e.credential_prompt_requested().endpoint_id())},
                        {"session_id", jid(e.credential_prompt_requested().session_id())}},
            "endpoint " + shortId(e.credential_prompt_requested().endpoint_id()));
    } else if (e.has_identity_decision_requested()) {
        set("identity-decision",
            QJsonObject{{"endpoint_id", jid(e.identity_decision_requested().endpoint_id())},
                        {"session_id", jid(e.identity_decision_requested().session_id())}},
            "endpoint " + shortId(e.identity_decision_requested().endpoint_id()));
    } else {
        // Clipboard, frame, cursor, window and UI events carry content the CLI must not print.
        return {};
    }
    return j;
}

R<void> cmdWatch(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    int budget = -1;  // forever
    if (c.a.options.contains("timeout")) {
        REMOTEWM_TRY(t, c.waitTimeoutMs());
        budget = *t;
    }
    long count = -1;
    if (c.a.options.contains("count")) {
        REMOTEWM_TRY(n, parseUInt(c.a, "count", 1, 1000000));
        count = *n;
    }
    v1::ClientToCore sub;
    sub.mutable_subscribe()->set_include_snapshot(!c.a.has("no-snapshot"));
    sub.mutable_subscribe()->set_audit(c.a.has("audit"));
    REMOTEWM_TRY(r, c.core->call(sub, "subscribe"));
    QElapsedTimer t;
    t.start();
    while (count != 0) {
        int left = 3600 * 1000;
        if (budget >= 0) {
            left = budget - static_cast<int>(t.elapsed());
            if (left <= 0)
                break;
        }
        REMOTEWM_TRY(ev, c.core->nextEvent(left));
        if (!ev->has_value())
            continue;
        std::string human;
        const QJsonObject j = eventJson(**ev, &human);
        if (j.isEmpty())
            continue;
        if (c.json)
            c.out() << dump(j, true) << std::endl;
        else
            c.out() << human << std::endl;
        if (count > 0)
            --count;
    }
    return {};
}

QJsonArray sessionMetrics(const auto& d) {
    return jarr(d.session_metrics(), [](const v1::SessionMetrics& m) {
        const auto& w = m.metrics();
        return QJsonValue(
            QJsonObject{{"session_id", jid(m.session_id())},
                        {"endpoint_id", jid(m.endpoint_id())},
                        {"state", qs(str(m.state()))},
                        {"visibility", qs(enumStr(v1::VisibilityTier_Name(m.visibility()), "VISIBILITY_TIER_"))},
                        {"state_duration_ms", static_cast<double>(m.state_duration_ms())},
                        {"reconnect_count", static_cast<double>(m.reconnect_count())},
                        {"worker_restarts", static_cast<double>(m.worker_restarts())},
                        {"frames_relayed", static_cast<double>(m.frames_relayed())},
                        {"relay_fps", m.relay_fps_x10() / 10.0},
                        {"worker_fps", w.current_fps_x10() / 10.0},
                        {"video_codec", qs(w.video_codec())},
                        {"damage_to_capture_us", static_cast<double>(w.damage_to_capture_us())},
                        {"capture_to_encode_us", static_cast<double>(w.capture_to_encode_us())},
                        {"receive_span_us", static_cast<double>(w.receive_span_us())},
                        {"bytes_received", static_cast<double>(w.bytes_received())},
                        {"frames_published", static_cast<double>(w.frames_published())},
                        {"frames_decoded", static_cast<double>(w.frames_decoded())},
                        {"frames_dropped", static_cast<double>(m.frames_dropped())},
                        {"decode_time_us_avg", static_cast<double>(w.decode_time_us_avg())},
                        {"round_trip_ms", static_cast<double>(w.round_trip_ms())},
                        {"worker_rss_bytes", static_cast<double>(w.rss_bytes())},
                        {"input_forwarded", static_cast<double>(m.input_forwarded())},
                        {"input_dropped", static_cast<double>(m.input_dropped())},
                        {"input_route_latency_us_avg", static_cast<double>(m.input_route_latency_us_avg())},
                        {"input_route_latency_us_max", static_cast<double>(m.input_route_latency_us_max())},
                        {"worker_input_latency_us_avg", static_cast<double>(w.input_latency_us_avg())}});
    });
}

R<void> cmdMetrics(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore request;
    request.mutable_get_diagnostics();
    REMOTEWM_TRY(response, c.core->call(request, "metrics"));
    c.out() << dump(sessionMetrics(response->get_diagnostics()), true) << std::endl;
    return {};
}

R<void> cmdDiagnostics(Ctx& c) {
    const QString outPath = c.a.opt("output");
    if (outPath.isEmpty())
        return usageError("diagnostics collect: --output <bundle.zip> is required");
    REMOTEWM_CHECK(c.ensureCore());
    auto doc = [](const QJsonValue& v) { return dump(v) + "\n"; };
    std::vector<std::pair<std::string, std::string>> files;

    v1::ClientToCore st;
    st.mutable_get_status();
    REMOTEWM_TRY(status, c.core->call(st, "status"));
    files.emplace_back("status.json", doc(toJson(status->get_status())));

    v1::ClientToCore dg;
    dg.mutable_get_diagnostics()->set_include_audit(!c.a.has("no-audit"));
    dg.mutable_get_diagnostics()->set_audit_limit(500);
    dg.mutable_get_diagnostics()->set_include_logs(true);                       // recent core logs, redacted by core
    dg.mutable_get_diagnostics()->set_include_names(c.a.has("include-names"));  // export policy: keep display names
    REMOTEWM_TRY(diag, c.core->call(dg, "diagnostics", 15000));
    const auto& d = diag->get_diagnostics();
    QJsonObject counters;
    for (const auto& [k, v] : d.counters())
        counters.insert(qs(k), static_cast<double>(v));
    files.emplace_back("counters.json", doc(counters));
    // Core's own document is already redacted by core (design 34.3).
    if (!d.json().empty())
        files.emplace_back("core-diagnostics.json", d.json());
    files.emplace_back("session-metrics.json", doc(sessionMetrics(d)));
    files.emplace_back("audit.json",
                       doc(jarr(d.audit(), [](const v1::AuditEvent& a) { return QJsonValue(toJson(a)); })));

    // Sanitised inventory: no host names, addresses, user names or MAC addresses.
    REMOTEWM_TRY(eps, listEndpoints(c));
    files.emplace_back("endpoints.json", doc(jarr(*eps, [](const v1::Endpoint& e) {
                           const auto* p = defaultProfile(e);
                           return QJsonValue(QJsonObject{{"id", jid(e.id())},
                                                         {"os", qs(str(e.os_family()))},
                                                         {"trust_zone", qs(str(e.trust_zone()))},
                                                         {"protocol", qs(p ? str(p->protocol()) : "")},
                                                         {"session_mode", qs(p ? str(p->session_mode()) : "")},
                                                         {"reachability", qs(str(e.status().reachability()))},
                                                         {"session_count", e.status().session_ids_size()},
                                                         {"last_error", jerr(e.status().last_error())}});
                       })));
    v1::ClientToCore ls;
    ls.mutable_list_sessions();
    REMOTEWM_TRY(sessions, c.core->call(ls, "list sessions"));
    files.emplace_back("sessions.json", doc(jarr(sessions->list_sessions().sessions(), [](const v1::Session& s) {
                           auto j = toJson(s);
                           const auto& caps = s.capabilities();
                           j.insert("capabilities_bytes", static_cast<double>(caps.ByteSizeLong()));
                           return QJsonValue(j);
                       })));
    v1::ClientToCore lt;
    lt.mutable_list_topologies();
    REMOTEWM_TRY(topo, c.core->call(lt, "list topologies"));
    files.emplace_back("topology.json", doc(jarr(topo->list_topologies().topologies(),
                                                 [](const v1::TopologyProfile& t) { return QJsonValue(toJson(t)); })));
    QJsonArray names;
    for (const auto& f : files)
        names.append(qs(f.first));
    files.emplace(
        files.begin(), "manifest.json",
        doc(QJsonObject{{"format", "remotewm-diagnostics-bundle/1"},
                        {"cli_version", kCliVersion},
                        {"core_version", qs(status->get_status().core_version())},
                        {"redaction", c.a.has("include-names")
                                          ? "no credentials, addresses, user names, clipboard data or keystrokes; "
                                            "endpoint display names kept (--include-names)"
                                          : "no credentials, host names, addresses, user names, clipboard data or "
                                            "keystrokes; hosts appear as endpoint-N aliases"},
                        {"files", names}}));
    const std::string zip = buildStoredZip(files);
    REMOTEWM_CHECK(writeFile(outPath, zip, true));
    std::string human = "Wrote diagnostics bundle " + outPath.toStdString() + " (" + std::to_string(zip.size()) +
                        " bytes). Contents (review before sharing):\n";
    QJsonArray jf;
    for (const auto& [n, data] : files) {
        human += "  " + n + "  " + std::to_string(data.size()) + " bytes\n";
        jf.append(QJsonObject{{"name", qs(n)}, {"bytes", static_cast<double>(data.size())}});
    }
    c.emitResult(QJsonObject{{"output", outPath}, {"bytes", static_cast<double>(zip.size())}, {"files", jf}}, human);
    return {};
}

// ---------------------------------------------------------------- desktop mode (ADR 0010)

QJsonObject toJson(const v1::ClientIdentity& c) {
    return QJsonObject{{"id", qs(c.id())}, {"name", qs(c.name())}, {"color", qs(c.color())}};
}
QJsonObject toJson(const v1::RemoteWindow& w, const v1::Endpoint* host) {
    return QJsonObject{{"window_id", static_cast<double>(w.window_id())},
                       {"session_id", jid(w.session_id())},
                       {"endpoint_id", host ? jid(host->id()) : QJsonValue()},
                       {"host", host ? qs(host->display_name()) : QString()},
                       {"title", qs(w.title())},
                       {"app", qs(w.app_id())},
                       {"wm_class", qs(w.wm_class())},
                       {"wm_instance", qs(w.wm_instance())},
                       {"role", qs(w.role())},
                       {"desktop_file", qs(w.desktop_file())},
                       {"x", w.rect().x()},
                       {"y", w.rect().y()},
                       {"width", static_cast<int>(w.rect().width())},
                       {"height", static_cast<int>(w.rect().height())},
                       {"minimised", (w.state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED) != 0},
                       {"maximised", w.maximised() || (w.state_flags() & v1::WINDOW_STATE_FLAG_MAXIMIZED) != 0},
                       {"fullscreen", w.fullscreen() || (w.state_flags() & v1::WINDOW_STATE_FLAG_FULLSCREEN) != 0},
                       {"focused", (w.state_flags() & v1::WINDOW_STATE_FLAG_FOCUSED) != 0},
                       {"popup", (w.state_flags() & v1::WINDOW_STATE_FLAG_POPUP) != 0},
                       {"modal", w.modal()},
                       {"urgent", w.urgent()},
                       {"transient_for", static_cast<double>(w.transient_for())},
                       {"icon_serial", static_cast<int>(w.icon_serial())},
                       {"focus_client_id", qs(w.focus_client_id())},
                       {"focus_client_name", qs(w.focus_client_name())},
                       {"focus_client_color", qs(w.focus_client_color())},
                       {"focused_by_other", w.focused_by_other()}};
}

R<std::vector<v1::Session>> listSessions(Ctx& c) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_list_sessions();
    REMOTEWM_TRY(resp, c.core->call(req, "list sessions"));
    return std::vector<v1::Session>(resp->list_sessions().sessions().begin(), resp->list_sessions().sessions().end());
}

R<std::pair<unsigned, unsigned>> parseSize(const QString& text, const std::string& what) {
    const auto wh = text.toLower().split('x');
    bool okW = false, okH = false;
    const unsigned w = wh.value(0).toUInt(&okW), h = wh.value(1).toUInt(&okH);
    if (wh.size() != 2 || !okW || !okH || w == 0 || h == 0 || w > 32767 || h > 32767)
        return usageError(what + " expects <width>x<height>");
    return std::make_pair(w, h);
}

R<void> cmdClient(Ctx& c, const std::string& verb) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    if (verb == "show")
        req.mutable_get_client_identity();
    else if (verb == "set-name")
        req.mutable_set_client_identity()->set_name(c.operand(2).toStdString());
    else
        req.mutable_set_client_identity()->set_color(c.operand(2).toStdString());
    REMOTEWM_TRY(resp, c.core->call(req, "client " + verb));
    const auto& ci = resp->client_identity().identity();
    c.emitResult(toJson(ci), "id:     " + ci.id() + "\nname:   " + ci.name() + "\ncolor:  " + ci.color());
    return {};
}

R<void> cmdWindowList(Ctx& c) {
    REMOTEWM_TRY(eps, listEndpoints(c));
    REMOTEWM_TRY(sessions, listSessions(c));
    std::string only;
    if (!c.operand(2).isEmpty()) {
        REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
        only = e->id();
    }
    QJsonArray arr;
    std::vector<std::vector<std::string>> rows;
    for (const auto& s : *sessions) {
        if (!only.empty() && s.endpoint_id() != only)
            continue;
        const v1::Endpoint* host = nullptr;
        for (const auto& e : *eps)
            if (e.id() == s.endpoint_id())
                host = &e;
        for (const auto& w : s.windows()) {
            arr.push_back(toJson(w, host));
            std::string state;
            auto add = [&](bool on, const char* word) {
                if (on)
                    state += (state.empty() ? "" : ",") + std::string(word);
            };
            add(w.maximised() || (w.state_flags() & v1::WINDOW_STATE_FLAG_MAXIMIZED), "max");
            add(w.fullscreen() || (w.state_flags() & v1::WINDOW_STATE_FLAG_FULLSCREEN), "full");
            add(w.state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED, "min");
            add(w.state_flags() & v1::WINDOW_STATE_FLAG_FOCUSED, "focused");
            add(w.state_flags() & v1::WINDOW_STATE_FLAG_POPUP, "popup");
            add(w.urgent(), "urgent");
            const std::string owner =
                w.focus_client_id().empty()
                    ? std::string()
                    : (w.focus_client_name().empty() ? w.focus_client_id().substr(0, 8) : w.focus_client_name()) +
                          (w.focused_by_other() ? "" : " (this client)");
            rows.push_back(
                {host ? (host->alias().empty() ? host->display_name() : host->alias()) : shortId(s.endpoint_id()),
                 std::to_string(w.window_id()), !w.wm_class().empty() ? w.wm_class() : w.app_id(),
                 std::to_string(w.rect().width()) + "x" + std::to_string(w.rect().height()), state, owner,
                 w.title().substr(0, 60)});
        }
    }
    c.emitResult(arr, rows.empty()
                          ? "No remote windows (seamless windows need a connected session with a seamless agent).\n"
                          : table({"HOST", "WINDOW", "APP", "SIZE", "STATE", "FOCUS OWNER", "TITLE"}, rows));
    return {};
}

R<void> cmdWindowAction(Ctx& c, const std::string& verb) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    bool ok = false;
    const qulonglong wid = c.operand(3).toULongLong(&ok, 0);
    if (!ok || wid == 0)
        return usageError("window " + verb + ": <window-id> is the number shown by `remotewm window list`");
    REMOTEWM_TRY(sessions, listSessions(c));
    const v1::Session* session = nullptr;
    for (const auto& s : *sessions) {
        if (s.endpoint_id() != e->id() || !s.projection_id().empty())
            continue;
        for (const auto& w : s.windows())
            if (w.window_id() == wid)
                session = &s;
    }
    if (!session)
        return bad(kExitNotFound, "not-found", "no window " + std::to_string(wid) + " on " + e->display_name());
    v1::ClientToCore req;
    auto* cmd = req.mutable_window_command()->mutable_command();
    cmd->set_session_id(session->id());
    cmd->set_window_id(wid);
    QString size = c.a.opt("size");
    if (verb == "resize")
        size = c.operand(4);
    if (verb == "maximise")
        cmd->set_action(v1::WINDOW_ACTION_MAXIMIZE);
    else if (verb == "restore")
        cmd->set_action(v1::WINDOW_ACTION_RESTORE);
    else if (verb == "fullscreen")
        cmd->set_action(v1::WINDOW_ACTION_FULLSCREEN);
    else if (verb == "unfullscreen")
        cmd->set_action(v1::WINDOW_ACTION_UNFULLSCREEN);
    else if (verb == "close")
        cmd->set_action(v1::WINDOW_ACTION_CLOSE);
    else if (verb == "minimise")
        cmd->set_action(v1::WINDOW_ACTION_MINIMIZE);
    else if (verb == "focus")
        cmd->set_action(v1::WINDOW_ACTION_FOCUS);
    else if (verb == "move") {
        cmd->set_action(v1::WINDOW_ACTION_MOVE);
        const QStringList xy = c.operand(4).split(',');
        if (xy.size() != 2)
            return usageError("window move: <x,y> in remote desktop pixels");
        cmd->mutable_rect()->set_x(xy[0].toInt());
        cmd->mutable_rect()->set_y(xy[1].toInt());
    } else
        cmd->set_action(v1::WINDOW_ACTION_RESIZE);
    if (!size.isEmpty()) {
        if (verb != "resize" && verb != "maximise")
            return usageError("window " + verb + ": --size applies to maximise only");
        REMOTEWM_TRY(wh, parseSize(size, verb == "resize" ? "window resize: <size>" : "window maximise: --size"));
        cmd->mutable_rect()->set_width(wh->first);
        cmd->mutable_rect()->set_height(wh->second);
    }
    REMOTEWM_TRY(resp, c.core->call(req, "window " + verb));
    c.emitResult(
        QJsonObject{{"window_id", static_cast<double>(wid)}, {"endpoint_id", jid(e->id())}, {"action", qs(verb)}},
        "Window " + std::to_string(wid) + " on " + e->display_name() + ": " + verb + " requested");
    return {};
}

R<void> cmdAppList(Ctx& c) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    v1::ClientToCore req;
    req.mutable_list_apps()->set_endpoint_id(e->id());
    req.mutable_list_apps()->set_refresh(c.a.has("refresh"));
    req.mutable_list_apps()->set_without_icons(true);
    REMOTEWM_TRY(t, c.waitTimeoutMs());
    REMOTEWM_TRY(resp, c.core->call(req, "app list", *t));
    QJsonArray arr;
    std::vector<std::vector<std::string>> rows;
    for (const auto& a : resp->list_apps().apps()) {
        std::string cats;
        for (const auto& x : a.categories())
            cats += (cats.empty() ? "" : ",") + x;
        arr.push_back(
            QJsonObject{{"id", qs(a.id())},
                        {"name", qs(a.name())},
                        {"generic_name", qs(a.generic_name())},
                        {"comment", qs(a.comment())},
                        {"categories", jarr(a.categories(), [](const std::string& x) { return QJsonValue(qs(x)); })}});
        rows.push_back({a.id(), a.name(), a.generic_name(), cats});
    }
    c.emitResult(arr, rows.empty() ? "No applications reported by " + e->display_name() + ".\n"
                                   : table({"ID", "NAME", "GENERIC", "CATEGORIES"}, rows));
    return {};
}

R<void> cmdAppLaunch(Ctx& c) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    v1::ClientToCore req;
    req.mutable_launch_app()->set_endpoint_id(e->id());
    req.mutable_launch_app()->set_app_id(c.operand(3).toStdString());
    REMOTEWM_TRY(t, c.waitTimeoutMs());
    REMOTEWM_TRY(resp, c.core->call(req, "app launch", *t));
    c.emitResult(QJsonObject{{"endpoint_id", jid(e->id())}, {"app_id", c.operand(3)}, {"launched", true}},
                 "Launched " + c.operand(3).toStdString() + " on " + e->display_name());
    return {};
}

// `remotewm endpoint trust <endpoint> <sha256>`: answer a pending identity review (trust on first use, or replacing a
// changed pin) for headless use. The fingerprint must be spelled out: nothing is accepted blindly.
R<void> cmdEndpointTrust(Ctx& c) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    std::string fp;
    for (QChar ch : c.operand(3))
        if (ch != ':')
            fp.push_back(static_cast<char>(ch.toLower().toLatin1()));
    if (fp.size() != 64)
        return usageError("endpoint trust expects the SHA-256 fingerprint (64 hex digits)");
    if (e->status().session_ids_size() == 0)
        return bad(kExitNotFound, "not-found", "the endpoint has no session awaiting review");
    v1::ClientToCore req;
    auto* d = req.mutable_certificate_decision();
    d->set_session_id(e->status().session_ids(0));
    d->mutable_decision()->set_accept(true);
    d->mutable_decision()->set_pin(true);
    d->mutable_decision()->set_fingerprint_sha256(fp);
    REMOTEWM_TRY(resp, c.core->call(req, "endpoint trust"));
    c.emitResult(QJsonObject{{"endpoint_id", jid(e->id())}, {"fingerprint_sha256", qs(fp)}, {"pinned", true}},
                 "Pinned " + fp + " for " + e->display_name());
    return {};
}

// ---- agentless RemoteApp list (ADR 0011): stored on the endpoint's default RDP profile ----
R<void> cmdRemoteApp(Ctx& c, const QString& verb) {
    REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
    v1::Endpoint edited = *e;
    v1::ConnectionProfile* p = nullptr;
    for (auto& cp : *edited.mutable_profiles())
        if (!p || cp.is_default())
            p = &cp;
    if (!p || p->protocol() != v1::PROTOCOL_RDP)
        return bad(kExitUsage, "usage", "RemoteApps need an endpoint with an RDP profile");
    if (verb == "list") {
        QJsonArray arr;
        std::vector<std::vector<std::string>> rows;
        for (const auto& a : p->remote_apps()) {
            std::string args;
            for (const auto& x : a.args())
                args += (args.empty() ? "" : " ") + x;
            arr.push_back(
                QJsonObject{{"id", qs(a.id())},
                            {"name", qs(a.name())},
                            {"program", qs(a.program())},
                            {"working_dir", qs(a.working_dir())},
                            {"args", jarr(a.args(), [](const std::string& x) { return QJsonValue(qs(x)); })}});
            rows.push_back({a.id(), a.name(), a.program(), args});
        }
        auto mode = p->protocol_options().find("seamless");
        const std::string m = mode == p->protocol_options().end() ? "off" : mode->second;
        c.emitResult(
            arr, "seamless=" + m + "\n" +
                     (rows.empty()
                          ? std::string(
                                "No RemoteApps pinned. Add one with `remotewm remoteapp add <endpoint> <program>`.\n")
                          : table({"ID", "NAME", "PROGRAM", "ARGS"}, rows)));
        return {};
    }
    std::string summary;
    if (verb == "add") {
        auto* a = p->add_remote_apps();
        a->set_program(c.operand(3).toStdString());
        for (int i = 4; i < c.a.positionals.size(); ++i)
            a->add_args(c.operand(i).toStdString());
        if (c.a.options.contains("name"))
            a->set_name(c.a.opt("name").toStdString());
        if (c.a.options.contains("workdir"))
            a->set_working_dir(c.a.opt("workdir").toStdString());
        if (c.a.options.contains("id"))
            a->set_id(c.a.opt("id").toStdString());
        summary = "Pinned RemoteApp " + c.operand(3).toStdString();
    } else if (verb == "remove") {
        const std::string id = c.operand(3).toStdString();
        auto* list = p->mutable_remote_apps();
        const int before = list->size();
        for (int i = list->size() - 1; i >= 0; --i)
            if (list->Get(i).id() == id)
                list->DeleteSubrange(i, 1);
        if (list->size() == before)
            return bad(kExitNotFound, "not-found", "no RemoteApp with id '" + id + "'");
        summary = "Removed RemoteApp " + id;
    } else if (verb == "mode") {
        const std::string m = c.operand(3).toStdString();
        if (m != "rail" && m != "auto" && m != "off")
            return usageError("remoteapp mode expects rail, auto or off");
        (*p->mutable_protocol_options())["seamless"] = m;
        summary = "seamless=" + m + " (takes effect at the next connect)";
    } else if (verb == "initial") {
        const std::string id = c.operand(3).toStdString();
        if (id == "none")
            p->mutable_protocol_options()->erase("rail.initial");
        else
            (*p->mutable_protocol_options())["rail.initial"] = id;
        summary = "RemoteApp started with the session: " + id;
    }
    v1::ClientToCore req;
    *req.mutable_upsert_endpoint()->mutable_endpoint() = edited;
    REMOTEWM_TRY(resp, c.core->call(req, "remoteapp " + verb.toStdString()));
    QJsonArray arr;
    for (const auto& cp : resp->upsert_endpoint().endpoint().profiles())
        for (const auto& a : cp.remote_apps())
            arr.push_back(QJsonObject{{"id", qs(a.id())}, {"program", qs(a.program())}});
    c.emitResult(arr, summary + " on " + e->display_name());
    return {};
}

std::string bytesHuman(std::uint64_t b) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1fG", static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

R<void> cmdHostStats(Ctx& c) {
    REMOTEWM_TRY(eps, listEndpoints(c));
    int budget = 4000;
    if (c.a.options.contains("timeout")) {
        REMOTEWM_TRY(t, c.waitTimeoutMs());
        budget = *t;
    }
    // The first request makes core subscribe to the agents' statistics; poll until every agent that can
    // report has delivered a sample (or the budget is spent).
    QElapsedTimer timer;
    timer.start();
    v1::GetHostStatsResponse stats;
    for (;;) {
        v1::ClientToCore req;
        req.mutable_get_host_stats();
        REMOTEWM_TRY(resp, c.core->call(req, "host stats"));
        stats = resp->get_host_stats();
        bool waiting = false;
        for (const auto& h : stats.hosts())
            waiting = waiting || (h.online() && h.sampled_unix_ms() == 0);
        if (!waiting || timer.elapsed() >= budget)
            break;
        QThread::msleep(200);
    }
    QJsonArray arr;
    std::vector<std::vector<std::string>> rows;
    for (const auto& h : stats.hosts()) {
        const v1::Endpoint* host = nullptr;
        for (const auto& e : *eps)
            if (e.id() == h.endpoint_id())
                host = &e;
        const bool sampled = h.sampled_unix_ms() != 0;
        arr.push_back(QJsonObject{{"endpoint_id", jid(h.endpoint_id())},
                                  {"host", host ? qs(host->display_name()) : QString()},
                                  {"online", h.online()},
                                  {"sampled", sampled},
                                  {"can_launch", h.can_launch()},
                                  {"agent_protocol", static_cast<int>(h.agent_protocol())},
                                  {"hostname", qs(h.hostname())},
                                  {"load1", h.load1()},
                                  {"load5", h.load5()},
                                  {"load15", h.load15()},
                                  {"cpus", static_cast<int>(h.cpus())},
                                  {"cpu_percent", h.cpu_percent()},
                                  {"mem_total", static_cast<double>(h.mem_total())},
                                  {"mem_available", static_cast<double>(h.mem_available())},
                                  {"swap_total", static_cast<double>(h.swap_total())},
                                  {"swap_free", static_cast<double>(h.swap_free())},
                                  {"uptime_s", static_cast<double>(h.uptime_s())},
                                  {"windows", static_cast<int>(h.windows())}});
        char load[48], cpu[16];
        std::snprintf(load, sizeof load, "%.2f %.2f %.2f", h.load1(), h.load5(), h.load15());
        std::snprintf(cpu, sizeof cpu, "%.1f%%", h.cpu_percent());
        const std::string name =
            host ? (host->alias().empty() ? host->display_name() : host->alias()) : shortId(h.endpoint_id());
        if (!sampled)
            rows.push_back(
                {name, h.hostname(),
                 h.online() ? "(no sample yet)" : "(agent v" + std::to_string(h.agent_protocol()) + ": no stats)", "",
                 "", "", "", std::to_string(h.windows())});
        else
            rows.push_back({name, h.hostname(), load, std::to_string(h.cpus()), cpu,
                            bytesHuman(h.mem_total() - std::min(h.mem_total(), h.mem_available())) + "/" +
                                bytesHuman(h.mem_total()),
                            std::to_string(h.uptime_s() / 3600) + "h", std::to_string(h.windows())});
    }
    c.emitResult(arr, rows.empty()
                          ? "No endpoint has a connected seamless agent.\n"
                          : table({"HOST", "HOSTNAME", "LOAD", "CPUS", "CPU", "MEM USED", "UPTIME", "WINDOWS"}, rows));
    return {};
}

R<void> cmdPresence(Ctx& c) {
    REMOTEWM_TRY(eps, listEndpoints(c));
    v1::ClientToCore req;
    req.mutable_list_presence();
    if (!c.operand(1).isEmpty()) {
        REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(1)));
        req.mutable_list_presence()->set_endpoint_id(e->id());
    }
    REMOTEWM_TRY(resp, c.core->call(req, "presence"));
    QJsonArray arr;
    std::vector<std::vector<std::string>> rows;
    for (const auto& p : resp->list_presence().endpoints()) {
        const v1::Endpoint* host = nullptr;
        for (const auto& e : *eps)
            if (e.id() == p.endpoint_id())
                host = &e;
        const std::string name =
            host ? (host->alias().empty() ? host->display_name() : host->alias()) : shortId(p.endpoint_id());
        QJsonArray clients;
        for (const auto& cl : p.clients()) {
            clients.push_back(QJsonObject{{"id", qs(cl.id())},
                                          {"name", qs(cl.name())},
                                          {"color", qs(cl.color())},
                                          {"input", cl.input()},
                                          {"self", cl.self()}});
            rows.push_back({name, cl.name(), cl.color(), yn(cl.input()), yn(cl.self()), cl.id()});
        }
        arr.push_back(QJsonObject{{"endpoint_id", jid(p.endpoint_id())},
                                  {"host", host ? qs(host->display_name()) : QString()},
                                  {"clients", clients}});
    }
    c.emitResult(arr, rows.empty()
                          ? "No presence information (needs a connected session with a protocol v3 seamless agent).\n"
                          : table({"HOST", "CLIENT", "COLOR", "INPUT", "SELF", "ID"}, rows));
    return {};
}

R<void> cmdPlacement(Ctx& c, const std::string& verb) {
    REMOTEWM_TRY(eps, listEndpoints(c));
    std::string endpoint;
    if (c.a.options.contains("endpoint")) {
        REMOTEWM_TRY(e, resolveEndpoint(c, c.a.opt("endpoint")));
        endpoint = e->id();
    }
    const std::string topology = c.a.opt("topology").toStdString();
    v1::ClientToCore req;
    if (verb == "clear") {
        auto* d = req.mutable_delete_window_placement();
        d->set_clear(true);
        d->set_endpoint_id(endpoint);
        d->set_topology_fingerprint(topology);
        REMOTEWM_TRY(resp, c.core->call(req, "placement clear"));
        const unsigned n = resp->delete_window_placement().deleted();
        c.emitResult(QJsonObject{{"deleted", static_cast<int>(n)}},
                     "Removed " + std::to_string(n) + " stored placement(s)");
        return {};
    }
    req.mutable_list_window_placements()->set_topology_fingerprint(topology);
    req.mutable_list_window_placements()->set_endpoint_id(endpoint);
    REMOTEWM_TRY(resp, c.core->call(req, "placement list"));
    QJsonArray arr;
    std::vector<std::vector<std::string>> rows;
    for (const auto& p : resp->list_window_placements().placements()) {
        const v1::Endpoint* host = nullptr;
        for (const auto& e : *eps)
            if (e.id() == p.endpoint_id())
                host = &e;
        arr.push_back(QJsonObject{{"id", jid(p.id())},
                                  {"endpoint_id", jid(p.endpoint_id())},
                                  {"host", host ? qs(host->display_name()) : QString()},
                                  {"app_key", qs(p.app_key())},
                                  {"title_key", qs(p.title_key())},
                                  {"ordinal", static_cast<int>(p.ordinal())},
                                  {"topology", qs(p.topology())},
                                  {"display_id", qs(p.display_id())},
                                  {"x", p.x()},
                                  {"y", p.y()},
                                  {"width", static_cast<int>(p.width())},
                                  {"height", static_cast<int>(p.height())},
                                  {"desktop", p.desktop()},
                                  {"snap", qs(p.snap())},
                                  {"minimised", p.minimised()},
                                  {"maximised", p.maximised()},
                                  {"last_used_unix_ms", static_cast<double>(p.last_used_unix_ms())}});
        std::string state = p.snap();
        if (p.maximised())
            state += (state.empty() ? "" : ",") + std::string("max");
        if (p.minimised())
            state += (state.empty() ? "" : ",") + std::string("min");
        rows.push_back(
            {host ? (host->alias().empty() ? host->display_name() : host->alias()) : shortId(p.endpoint_id()),
             p.app_key(), p.title_key(), std::to_string(p.ordinal()),
             std::to_string(p.x()) + "," + std::to_string(p.y()) + " " + std::to_string(p.width()) + "x" +
                 std::to_string(p.height()),
             std::to_string(p.desktop()), p.display_id(), state, p.topology().substr(0, 16)});
    }
    c.emitResult(
        arr, rows.empty()
                 ? "No stored window placements.\n"
                 : table({"HOST", "APP", "TITLE", "#", "GEOMETRY", "DESKTOP", "DISPLAY", "STATE", "TOPOLOGY"}, rows));
    return {};
}

// ---------------------------------------------------------------- file transfers (ADR 0012)

std::string str(v1::TransferState v) {
    return enumStr(v1::TransferState_Name(v), "TRANSFER_STATE_");
}
std::string str(v1::TransferDirection v) {
    return enumStr(v1::TransferDirection_Name(v), "TRANSFER_DIRECTION_");
}

std::string sizeHuman(std::uint64_t b) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(b);
    int u = 0;
    while (v >= 1000.0 && u < 4) {
        v /= 1000.0;
        ++u;
    }
    char buf[32];
    if (u == 0)
        std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(b));
    else
        std::snprintf(buf, sizeof buf, "%.1f %s", v, units[u]);
    return buf;
}

bool transferFinished(v1::TransferState s) {
    return s == v1::TRANSFER_STATE_COMPLETE || s == v1::TRANSFER_STATE_FAILED || s == v1::TRANSFER_STATE_CANCELLED ||
           s == v1::TRANSFER_STATE_REFUSED;
}

QJsonObject transferJson(const v1::Transfer& t) {
    auto party = [](const v1::TransferParty& p) {
        return QJsonObject{{"endpoint_id", jid(p.endpoint_id())},
                           {"session_id", jid(p.session_id())},
                           {"name", qs(p.name())},
                           {"window_id", static_cast<double>(p.window_id())},
                           {"window_title", qs(p.window_title())},
                           {"zone", qs(p.zone())},
                           {"tier", qs(p.tier())}};
    };
    QJsonArray paths;
    for (const auto& p : t.local_paths())
        paths.push_back(qs(p));
    return QJsonObject{
        {"id", qs(t.id_hex())},
        {"direction", qs(str(t.direction()))},
        {"source", party(t.source())},
        {"target", party(t.target())},
        {"mechanism", qs(t.mechanism())},
        {"files", static_cast<int>(t.file_count())},
        {"directories", static_cast<int>(t.directory_count())},
        {"total_bytes", static_cast<double>(t.total_bytes())},
        {"first_name", qs(t.first_name())},
        {"state", qs(str(t.state()))},
        {"state_detail", qs(t.state_detail())},
        {"bytes_done", static_cast<double>(t.bytes_done())},
        {"files_done", static_cast<int>(t.files_done())},
        {"rate_bytes_per_s", static_cast<double>(t.rate_bytes_per_s())},
        {"eta_ms", static_cast<double>(t.eta_ms())},
        {"error", qs(t.error())},
        {"error_text", qs(t.error_text())},
        {"local_paths", paths},
        {"staging_dir", qs(t.staging_dir())},
        {"drop", QJsonObject{{"x", t.drop_x()}, {"y", t.drop_y()}}},
        {"lazy", t.lazy()},
        {"auto_paste", t.auto_paste()},
        {"remote_reads", static_cast<double>(t.remote_reads())},
        {"confirmation_text", qs(t.confirmation_text())},
        {"source_transfer_id", t.source_transfer_id().size() == 16
                                   ? qs(QByteArray::fromStdString(t.source_transfer_id()).toHex().toStdString())
                                   : QString()}};
}

std::string transferLine(const v1::Transfer& t) {
    std::string s = t.id_hex().substr(0, 8) + "  " + str(t.state());
    if (t.total_bytes())
        s += "  " + sizeHuman(t.bytes_done()) + "/" + sizeHuman(t.total_bytes());
    if (t.rate_bytes_per_s())
        s += "  " + sizeHuman(t.rate_bytes_per_s()) + "/s";
    if (t.eta_ms() > 0)
        s += "  ETA " + std::to_string((t.eta_ms() + 999) / 1000) + " s";
    if (!t.state_detail().empty())
        s += "  (" + t.state_detail() + ")";
    return s;
}

R<std::vector<v1::Transfer>> listTransfers(Ctx& c, bool all) {
    REMOTEWM_CHECK(c.ensureCore());
    v1::ClientToCore req;
    req.mutable_list_transfers()->set_include_finished(all);
    REMOTEWM_TRY(resp, c.core->call(req, "transfer list"));
    return std::vector<v1::Transfer>(resp->list_transfers().transfers().begin(),
                                     resp->list_transfers().transfers().end());
}

// A transfer by (a prefix of) its 32-hex id.
R<v1::Transfer> resolveTransfer(Ctx& c, const QString& ref) {
    REMOTEWM_TRY(all, listTransfers(c, true));
    const std::string r = ref.toLower().toStdString();
    if (r.size() < 4)
        return bad(kExitUsage, "usage", "give at least 4 hex digits of the transfer id");
    std::vector<v1::Transfer> hits;
    for (const auto& t : *all)
        if (t.id_hex().rfind(r, 0) == 0)
            hits.push_back(t);
    if (hits.empty())
        return bad(kExitNotFound, "not-found", "no transfer " + r);
    if (hits.size() > 1)
        return bad(kExitAmbiguous, "ambiguous", "several transfers start with " + r);
    return hits.front();
}

R<std::pair<int, int>> parsePoint(const QString& s) {
    const auto parts = s.split(',');
    bool okx = false, oky = false;
    if (parts.size() != 2)
        return usageError("--at expects x,y");
    const int x = parts[0].toInt(&okx), y = parts[1].toInt(&oky);
    if (!okx || !oky)
        return usageError("--at expects x,y");
    return std::pair<int, int>{x, y};
}

// Follows transfer_changed events until the transfer ends (or the timeout). Progress goes to stderr.
R<void> followTransfer(Ctx& c, v1::Transfer t, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    std::string last;
    auto show = [&](const v1::Transfer& x) {
        const std::string line = transferLine(x);
        if (!c.json && line != last)
            c.err() << line << '\n';
        last = line;
        if (x.state() == v1::TRANSFER_STATE_AWAITING_CONFIRMATION && !c.json)
            c.err() << "  " << x.confirmation_text() << "\n  confirm in the shell or with `remotewm transfer confirm "
                    << x.id_hex().substr(0, 8) << "` (`--deny` to refuse)\n";
    };
    show(t);
    while (!transferFinished(t.state())) {
        const int left = timeoutMs - static_cast<int>(timer.elapsed());
        if (left <= 0)
            return bad(kExitTimeout, "timeout", "transfer " + t.id_hex().substr(0, 8) + " still " + str(t.state()));
        REMOTEWM_TRY(ev, c.core->nextEvent(std::min(left, 1000)));
        if (!ev->has_value())
            continue;
        const auto& e = **ev;
        if (e.has_transfer_changed() && e.transfer_changed().transfer().transfer_id() == t.transfer_id()) {
            t = e.transfer_changed().transfer();
            show(t);
        }
    }
    c.emitResult(transferJson(t), transferLine(t) + (t.error_text().empty() ? "" : "\n  " + t.error_text()));
    if (t.state() == v1::TRANSFER_STATE_COMPLETE)
        return {};
    if (t.state() == v1::TRANSFER_STATE_REFUSED)
        return bad(kExitRejected, t.error(), t.error_text());
    if (t.state() == v1::TRANSFER_STATE_CANCELLED)
        return bad(kExitFailure, "cancelled", t.error_text());
    return bad(kExitFailure, t.error().empty() ? "failed" : t.error(), t.error_text());
}

R<void> subscribeQuiet(Ctx& c) {
    v1::ClientToCore sub;
    sub.mutable_subscribe()->set_include_snapshot(false);
    REMOTEWM_TRY(r, c.core->call(sub, "subscribe"));
    return {};
}

R<void> cmdTransfer(Ctx& c, const std::string& verb) {
    REMOTEWM_CHECK(c.ensureCore());
    if (verb == "list") {
        REMOTEWM_TRY(all, listTransfers(c, c.a.has("all")));
        QJsonArray arr;
        std::vector<std::vector<std::string>> rows;
        for (const auto& t : *all) {
            arr.push_back(transferJson(t));
            const std::string pct =
                t.total_bytes()
                    ? std::to_string(t.bytes_done() * 100 / std::max<std::uint64_t>(1, t.total_bytes())) + "%"
                    : "-";
            rows.push_back({t.id_hex().substr(0, 8), str(t.direction()), t.source().name(), t.target().name(),
                            t.mechanism(), std::to_string(t.file_count()), sizeHuman(t.total_bytes()), str(t.state()),
                            pct, t.rate_bytes_per_s() ? sizeHuman(t.rate_bytes_per_s()) + "/s" : ""});
        }
        c.emitResult(arr, rows.empty() ? "No transfers.\n"
                                       : table({"ID", "DIRECTION", "FROM", "TO", "MECHANISM", "FILES", "SIZE", "STATE",
                                                "DONE", "RATE"},
                                               rows));
        return {};
    }
    if (verb == "show") {
        REMOTEWM_TRY(t, resolveTransfer(c, c.operand(2)));
        std::string human = transferLine(*t) + "\n  " + str(t->direction()) + " " + t->source().name() + " -> " +
                            t->target().name() + " (" + t->mechanism() + ")\n  " + std::to_string(t->file_count()) +
                            " file(s), " + std::to_string(t->directory_count()) + " folder(s), " +
                            sizeHuman(t->total_bytes());
        if (!t->error_text().empty())
            human += "\n  error: " + t->error_text();
        for (const auto& p : t->local_paths())
            human += "\n  " + p;
        c.emitResult(transferJson(*t), human);
        return {};
    }
    if (verb == "cancel" || verb == "confirm") {
        REMOTEWM_TRY(t, resolveTransfer(c, c.operand(2)));
        v1::ClientToCore req;
        if (verb == "cancel")
            req.mutable_cancel_transfer()->set_transfer_id(t->transfer_id());
        else {
            req.mutable_confirm_transfer()->set_transfer_id(t->transfer_id());
            req.mutable_confirm_transfer()->set_allow(!c.a.has("deny"));
        }
        REMOTEWM_TRY(resp, c.core->call(req, "transfer " + verb));
        c.emitResult(transferJson(resp->transfer().transfer()), transferLine(resp->transfer().transfer()));
        return {};
    }
    REMOTEWM_TRY(timeout, c.waitTimeoutMs());
    const int waitMs = c.a.options.contains("timeout") ? *timeout : 3600 * 1000;
    if (verb == "accept") {
        REMOTEWM_TRY(t, resolveTransfer(c, c.operand(2)));
        REMOTEWM_CHECK(subscribeQuiet(c));
        v1::ClientToCore req;
        req.mutable_start_transfer()->set_transfer_id(t->transfer_id());
        REMOTEWM_TRY(resp, c.core->call(req, "transfer accept"));
        if (c.a.has("no-wait")) {
            c.emitResult(transferJson(resp->transfer().transfer()), transferLine(resp->transfer().transfer()));
            return {};
        }
        return followTransfer(c, resp->transfer().transfer(), waitMs);
    }
    if (verb == "send" || verb == "relay") {
        REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
        v1::ClientToCore req;
        auto* st = req.mutable_start_transfer();
        st->set_target_endpoint_id(e->id());
        if (verb == "send") {
            for (int i = 3; i < c.a.positionals.size(); ++i) {
                const QString p = c.a.positionals[i];
                if (p.contains("://"))
                    return usageError("only local files can be sent (got a URL)");
                st->add_local_paths(QFileInfo(p).absoluteFilePath().toStdString());
            }
        } else {
            REMOTEWM_TRY(src, resolveTransfer(c, c.operand(3)));
            st->set_source_transfer_id(src->transfer_id());
        }
        if (c.a.options.contains("window")) {
            bool ok = false;
            const qulonglong w = c.a.opt("window").toULongLong(&ok, 0);
            if (!ok)
                return usageError("--window expects a window id (see `remotewm window list`)");
            st->set_target_window_id(w);
        }
        if (c.a.options.contains("at")) {
            REMOTEWM_TRY(pt, parsePoint(c.a.opt("at")));
            st->set_x(pt->first);
            st->set_y(pt->second);
        }
        if (c.a.options.contains("auto-paste")) {
            const QString ap = c.a.opt("auto-paste");
            if (ap != "on" && ap != "off")
                return usageError("--auto-paste expects on|off");
            st->set_auto_paste(ap.toStdString());
        }
        st->set_drop(true);
        REMOTEWM_CHECK(subscribeQuiet(c));
        REMOTEWM_TRY(resp, c.core->call(req, "transfer " + verb));
        if (c.a.has("no-wait")) {
            c.emitResult(transferJson(resp->transfer().transfer()), transferLine(resp->transfer().transfer()));
            return {};
        }
        return followTransfer(c, resp->transfer().transfer(), waitMs);
    }
    if (verb == "drag-out") {
        // Scripted drag-out: the remote drag must already be in progress (e.g. xdotool on the endpoint).
        REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
        bool ok = false;
        const qulonglong w = c.operand(3).toULongLong(&ok, 0);
        if (!ok)
            return usageError("drag-out expects a window id");
        REMOTEWM_TRY(sessions, [&]() -> R<v1::Response> {
            v1::ClientToCore ls;
            ls.mutable_list_sessions();
            return c.core->call(ls, "list sessions");
        }());
        std::string sessionId;
        for (const auto& s : sessions->list_sessions().sessions())
            if (s.endpoint_id() == e->id() && s.projection_id().empty())
                sessionId = s.id();
        if (sessionId.empty())
            return bad(kExitNotFound, "not-found", e->display_name() + " has no session");
        v1::ClientToCore req;
        auto* d = req.mutable_drag_out();
        d->set_session_id(sessionId);
        d->set_window_id(w);
        if (c.a.options.contains("at")) {
            REMOTEWM_TRY(pt, parsePoint(c.a.opt("at")));
            d->set_x(pt->first);
            d->set_y(pt->second);
        }
        d->set_buttons(1);
        REMOTEWM_CHECK(subscribeQuiet(c));
        REMOTEWM_TRY(resp, c.core->call(req, "transfer drag-out", 10000));
        const v1::Transfer t = resp->transfer().transfer();
        auto end = [&](bool dropped) {
            v1::ClientToCore er;
            er.mutable_end_drag_out()->set_transfer_id(t.transfer_id());
            er.mutable_end_drag_out()->set_dropped(dropped);
            (void)c.core->call(er, "transfer end-drag-out");
        };
        auto r = followTransfer(c, t, waitMs);
        end(r.has_value());
        return r;
    }
    return usageError("unknown transfer verb");
}

R<void> dispatch(Ctx& c, const CommandSpec& spec) {
    const std::string g = spec.group, v = spec.verb;
    if (g == "client")
        return cmdClient(c, v);
    if (g == "window")
        return v == "list" ? cmdWindowList(c) : cmdWindowAction(c, v);
    if (g == "app")
        return v == "list" ? cmdAppList(c) : cmdAppLaunch(c);
    if (g == "remoteapp")
        return cmdRemoteApp(c, QString::fromStdString(v));
    if (g == "host")
        return cmdHostStats(c);
    if (g == "presence")
        return cmdPresence(c);
    if (g == "transfer")
        return cmdTransfer(c, v);
    if (g == "placement")
        return cmdPlacement(c, v);
    if (g == "status")
        return cmdStatus(c);
    if (g == "watch")
        return cmdWatch(c);
    if (g == "endpoint") {
        if (v == "list")
            return cmdEndpointList(c);
        if (v == "show")
            return cmdEndpointShow(c);
        if (v == "add")
            return cmdEndpointAdd(c);
        if (v == "remove")
            return cmdEndpointRemove(c);
        if (v == "test") {
            REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
            REMOTEWM_TRY(t, c.waitTimeoutMs());
            REMOTEWM_TRY(r, invoke(c, "endpoint.test", {{"endpoint", idStr(e->id())}}, true, *t));
            std::string human = e->display_name() + ": test completed";
            for (const auto& [k, val] : r->result())
                human += "\n  " + k + ": " + val;
            c.emitResult(invokeJson("endpoint.test", *r), human);
            return {};
        }
        if (v == "wake")
            return cmdEndpointAction(c, "session.wake", "Wake requested for", true, WaitFor::Awake);
        if (v == "connect")
            return cmdEndpointAction(c, "session.connect", "Connect requested for", true);
        if (v == "disconnect")
            return cmdEndpointAction(c, "session.disconnect", "Disconnect requested for", false);
        if (v == "focus")
            return cmdEndpointFocus(c);
        if (v == "desktops")
            return cmdEndpointDesktops(c);
        if (v == "companion")
            return cmdEndpointCompanion(c);
        if (v == "trust")
            return cmdEndpointTrust(c);
    }
    if (g == "projection") {
        if (v == "list")
            return cmdProjectionList(c);
        if (v == "publish")
            return cmdProjectionPublish(c);
        if (v == "stop")
            return cmdProjectionAction(c, "projection.stop", "Stop requested for");
        if (v == "focus")
            return cmdProjectionAction(c, "projection.focus", "Focus requested for");
        if (v == "remove")
            return cmdProjectionRemove(c);
    }
    if (g == "workspace") {
        if (v == "list")
            return cmdWorkspaceList(c);
        if (v == "activate")
            return cmdWorkspaceActivate(c);
        if (v == "export")
            return cmdWorkspaceExport(c);
    }
    if (g == "topology")
        return cmdTopologyList(c);
    if (g == "clipboard")
        return simpleInvoke(c, "clipboard.clear", {}, "Clipboard cleared");
    if (g == "audio") {
        if (v == "mute-all")
            return simpleInvoke(c, "audio.mute_all", {{"state", "on"}}, "All remote audio muted");
        if (v == "follow-focus")
            return simpleInvoke(c, "audio.follow_focus", {}, "Audio follows focus");
        if (v == "status")
            return simpleInvoke(c, "audio.status", {}, "Audio policy");
        if (v == "pin") {
            std::map<std::string, std::string> args;
            if (!c.operand(2).isEmpty()) {
                REMOTEWM_TRY(e, resolveEndpoint(c, c.operand(2)));
                args["endpoint"] = idStr(e->id());
            }
            return simpleInvoke(c, "audio.pin.toggle", args, "Audio pin toggled");
        }
    }
    if (g == "relay" || g == "companion") {  // `companion` is the same store: a relay is a companion with relay.wake
        if (v == "enrol")
            return cmdRelayEnrol(c);
        if (v == "list")
            return cmdRelayList(c);
        if (v == "remove")
            return cmdRelayRemove(c);
    }
    if (g == "session" && v == "end-of-day") {
        std::map<std::string, std::string> args;
        if (c.a.options.contains("mode"))
            args["mode"] = c.a.opt("mode").toLower().replace('-', '_').toStdString();
        return simpleInvoke(c, "session.end_of_day", args,
                            "End of day (remote transports only; no endpoint is logged out)");
    }
    if (g == "policy") {
        if (v == "get")
            return simpleInvoke(c, "policy.get", {}, "Core policy");
        return simpleInvoke(c, "policy.set",
                            {{"key", c.operand(2).toStdString()}, {"value", c.operand(3).toStdString()}},
                            "Policy updated");
    }
    if (g == "security") {
        if (v == "shield")
            return simpleInvoke(c, "security.shield", {}, "Shield engaged");
        return simpleInvoke(c, "security.unshield", {}, "Shield release requested");
    }
    if (g == "diagnostics")
        return v == "metrics" ? cmdMetrics(c) : cmdDiagnostics(c);
    if (g == "command")
        return v == "list" ? cmdCommandList(c) : cmdCommandInvoke(c);
    if (g == "credential")
        return cmdCredentialSet(c);
    return usageError("unknown command");
}

const QSet<QString>& valueOptions() {
    static const QSet<QString> k{"socket",         "timeout",   "output",     "name",     "alias",
                                 "protocol",       "host",      "port",       "username", "domain",
                                 "mode",           "os",        "trust-zone", "slot",     "mac",
                                 "relay",          "color",     "kind",       "count",    "option",
                                 "scopes",         "companion", "size",       "gateway",  "gateway-username",
                                 "gateway-domain", "drive",     "topology",   "endpoint", "clipboard",
                                 "workdir",        "id",        "window",     "at",       "auto-paste"};
    return k;
}
const QSet<QString>& flagOptions() {
    static const QSet<QString> k{"json",
                                 "wait",
                                 "allow-unencrypted",
                                 "password-stdin",
                                 "help",
                                 "version",
                                 "refresh",
                                 "include-endpoints",
                                 "audit",
                                 "no-audit",
                                 "no-snapshot",
                                 "code-stdin",
                                 "include-names",
                                 "confirm",
                                 "destroy",
                                 "view-only",
                                 "all",
                                 "deny",
                                 "no-wait"};
    return k;
}

}  // namespace

// ---------------------------------------------------------------- public

Result<ParsedArgs> parseArgs(const QStringList& args) {
    ParsedArgs out;
    bool onlyPositionals = false;
    for (int i = 0; i < args.size(); ++i) {
        const QString& a = args[i];
        if (onlyPositionals || !a.startsWith('-') || a == "-") {
            out.positionals.push_back(a);
            continue;
        }
        if (a == "--") {
            onlyPositionals = true;
            continue;
        }
        if (a == "-h") {
            out.flags.push_back("help");
            continue;
        }
        QString name = a.startsWith("--") ? a.mid(2) : QString();
        std::optional<QString> value;
        if (a.startsWith("-o") && !a.startsWith("--")) {
            name = "output";
            if (a.size() > 2)
                value = a.mid(2);
        }
        if (const auto eq = name.indexOf('='); eq >= 0) {
            value = name.mid(eq + 1);
            name = name.left(eq);
        }
        const QString lowerName = name.toLower();
        const bool secretLike =
            (lowerName.startsWith("pass") || lowerName.startsWith("secret") || lowerName == "pw" ||
             lowerName == "pwd" || lowerName == "code" || lowerName == "enrol-code" || a.startsWith("-p")) &&
            lowerName != "password-stdin";
        if (secretLike)
            return fail(ErrorCode::InvalidArgument,
                        "secrets are never accepted on the command line (they leak via shell history and the process "
                        "list). Use `remotewm credential set <endpoint>` (no-echo prompt) or `--password-stdin`.");
        if (flagOptions().contains(name)) {
            if (value)
                return fail(ErrorCode::InvalidArgument, "option --" + name.toStdString() + " takes no value");
            if (!out.flags.contains(name))
                out.flags.push_back(name);
        } else if (valueOptions().contains(name)) {
            if (!value) {
                if (i + 1 >= args.size())
                    return fail(ErrorCode::InvalidArgument, "option --" + name.toStdString() + " requires a value");
                value = args[++i];
            }
            if (out.options.contains(name))
                return fail(ErrorCode::InvalidArgument, "option --" + name.toStdString() + " given more than once");
            out.options.insert(name, *value);
        } else {
            return fail(ErrorCode::InvalidArgument, "unknown option '" + a.toStdString() + "'");
        }
    }
    return out;
}

const std::vector<CommandSpec>& commandTable() {
    static const std::vector<CommandSpec> k{
        {"status", "", 0, 0, "remotewm status"},
        {"watch", "", 0, 0, "remotewm watch [--audit] [--no-snapshot] [--count n] [--timeout s]"},
        {"endpoint", "list", 0, 0, "remotewm endpoint list"},
        {"endpoint", "trust", 2, 2,
         "remotewm endpoint trust <alias-or-id> <sha256-fingerprint>   (pin the identity awaiting review)"},
        {"endpoint", "show", 1, 1, "remotewm endpoint show <alias-or-id>"},
        {"endpoint", "add", 0, 0,
         "remotewm endpoint add --protocol rdp|vnc --host <host> [--name n] [--alias a] [--port p] [--username u] "
         "[--domain d]\n"
         "                 [--mode session|console-mirror|current-session-share] [--os windows|linux|macos|other]\n"
         "                 [--trust-zone z] [--slot 1-9] [--mac aa:bb:cc:dd:ee:ff] [--relay <relay-name>] [--color "
         "#rrggbb]\n"
         "                 [--companion <companion-name>]\n"
         "                 [--gateway host[:port] [--gateway-username u] [--gateway-domain d]] [--drive ro|rw]   "
         "(rdp)\n"
         "                 [--allow-unencrypted] [--clipboard off|to-remote|from-remote|both] [--option "
         "key=value[,key=value]]\n"
         "                 macOS Screen Sharing: --username is the macOS account name and the credential is that\n"
         "                 account's login password (not a VNC password); Apple auth does not encrypt the session,\n"
         "                 so off a tunnel it needs --allow-unencrypted"},
        {"endpoint", "remove", 1, 1, "remotewm endpoint remove <alias-or-id>"},
        {"endpoint", "test", 1, 1, "remotewm endpoint test <alias-or-id> [--timeout s]"},
        {"endpoint", "wake", 1, 1, "remotewm endpoint wake <alias-or-id> [--wait [--timeout s]]"},
        {"endpoint", "connect", 1, 1, "remotewm endpoint connect <alias-or-id> [--wait [--timeout s]]"},
        {"endpoint", "disconnect", 1, 1, "remotewm endpoint disconnect <alias-or-id>"},
        {"endpoint", "focus", 1, 1, "remotewm endpoint focus <alias-or-id>"},
        {"endpoint", "desktops", 1, 1, "remotewm endpoint desktops <alias-or-id> [--refresh]"},
        {"projection", "list", 0, 0, "remotewm projection list"},
        {"endpoint", "companion", 2, 2, "remotewm endpoint companion <alias-or-id> <companion-name|none>"},
        {"projection", "publish", 1, 2,
         "remotewm projection publish <endpoint> <desktop-id-or-name> [--name <alias>] [--size WxH] [--view-only] "
         "[--confirm]\n"
         "                       [--wait [--timeout s]]        (or: remotewm projection publish <projection> to start "
         "it again)"},
        {"projection", "stop", 1, 1,
         "remotewm projection stop <projection> [--destroy --confirm]   (default: transport only)"},
        {"projection", "focus", 1, 1, "remotewm projection focus <projection>"},
        {"projection", "remove", 1, 1, "remotewm projection remove <projection>"},
        {"workspace", "list", 0, 0, "remotewm workspace list"},
        {"workspace", "activate", 1, 1, "remotewm workspace activate <name>"},
        {"workspace", "export", 1, 1, "remotewm workspace export <name> [--output file] [--include-endpoints]"},
        {"topology", "list", 0, 0, "remotewm topology list"},
        {"clipboard", "clear", 0, 0, "remotewm clipboard clear"},
        {"audio", "mute-all", 0, 0, "remotewm audio mute-all"},
        {"audio", "follow-focus", 0, 0, "remotewm audio follow-focus"},
        {"audio", "pin", 0, 1, "remotewm audio pin [<alias-or-id>]   (toggle; default: focused endpoint)"},
        {"audio", "status", 0, 0, "remotewm audio status"},
        {"relay", "enrol", 1, 1, "remotewm relay enrol <host[:port]> --code-stdin [--name <relay-name>] [--timeout s]"},
        {"relay", "list", 0, 0, "remotewm relay list"},
        {"relay", "remove", 1, 1, "remotewm relay remove <relay-name>"},
        {"companion", "enrol", 1, 1,
         "remotewm companion enrol <host[:port]> --code-stdin [--scopes health,projection,seamless,...] [--name "
         "<name>] [--timeout s]"},
        {"companion", "list", 0, 0, "remotewm companion list"},
        {"companion", "remove", 1, 1, "remotewm companion remove <name>"},
        {"session", "end-of-day", 0, 0,
         "remotewm session end-of-day [--mode keep|disconnect-all|disconnect-sensitive]"},
        {"policy", "get", 0, 0, "remotewm policy get"},
        {"policy", "set", 2, 2,
         "remotewm policy set <lock_policy|sensitive_zones|end_of_day|restore_on_start|controller_trust_zone> <value>"},
        {"security", "shield", 0, 0, "remotewm security shield"},
        {"security", "unshield", 0, 0, "remotewm security unshield"},
        {"diagnostics", "metrics", 0, 0, "remotewm diagnostics metrics"},
        {"diagnostics", "collect", 0, 0,
         "remotewm diagnostics collect --output <bundle.zip> [--no-audit] [--include-names]"},
        {"command", "list", 0, 0, "remotewm command list"},
        {"command", "invoke", 1, -1, "remotewm command invoke <command-id> [key=value ...] [--wait]"},
        {"credential", "set", 1, 1,
         "remotewm credential set <endpoint> [--username u] [--domain d] [--name n] [--kind k] [--password-stdin]"},
        // desktop mode (ADR 0010)
        {"client", "show", 0, 0,
         "remotewm client show                 (this controller as other clients of an endpoint see it)"},
        {"client", "set-name", 1, 1, "remotewm client set-name <name>"},
        {"client", "set-color", 1, 1, "remotewm client set-color <#rrggbb|default>"},
        {"window", "list", 0, 1, "remotewm window list [<endpoint>]"},
        {"window", "maximise", 2, 2,
         "remotewm window maximise <endpoint> <window-id> [--size WxH]   (size = this client's work area)"},
        {"window", "restore", 2, 2, "remotewm window restore <endpoint> <window-id>"},
        {"window", "resize", 3, 3, "remotewm window resize <endpoint> <window-id> <WxH>"},
        {"window", "fullscreen", 2, 2, "remotewm window fullscreen <endpoint> <window-id>"},
        {"window", "unfullscreen", 2, 2, "remotewm window unfullscreen <endpoint> <window-id>"},
        {"window", "close", 2, 2,
         "remotewm window close <endpoint> <window-id>   (shared: the window closes on the endpoint)"},
        {"window", "minimise", 2, 2, "remotewm window minimise <endpoint> <window-id>   (on the endpoint)"},
        {"window", "focus", 2, 2, "remotewm window focus <endpoint> <window-id>"},
        {"window", "move", 3, 3, "remotewm window move <endpoint> <window-id> <x,y>   (remote desktop position)"},
        {"app", "list", 1, 1, "remotewm app list <endpoint> [--refresh] [--timeout s]"},
        {"app", "launch", 2, 2,
         "remotewm app launch <endpoint> <app-id>   (a catalogue id from `remotewm app list`, never a command line)"},
        {"remoteapp", "list", 1, 1,
         "remotewm remoteapp list <endpoint>   (agentless launcher: pinned RemoteApp programs)"},
        {"remoteapp", "add", 2, 66,
         "remotewm remoteapp add <endpoint> <program|||alias> [--name n] [--workdir dir] [--id id] [-- arg ...]"},
        {"remoteapp", "remove", 2, 2, "remotewm remoteapp remove <endpoint> <id>"},
        {"remoteapp", "mode", 2, 2,
         "remotewm remoteapp mode <endpoint> rail|auto|off   (RemoteApp negotiation, next connect)"},
        {"remoteapp", "initial", 2, 2,
         "remotewm remoteapp initial <endpoint> <id|none>   (program started with the session; default: the first "
         "pinned)"},
        {"host", "stats", 0, 0, "remotewm host stats [--timeout s]"},
        {"presence", "", 0, 1, "remotewm presence [<endpoint>]"},
        {"placement", "list", 0, 0, "remotewm placement list [--endpoint e] [--topology fingerprint]"},
        {"placement", "clear", 0, 0, "remotewm placement clear [--endpoint e] [--topology fingerprint]"},
        {"transfer", "list", 0, 0,
         "remotewm transfer list [--all]   (file drag and drop; --all includes finished ones)"},
        {"transfer", "show", 1, 1, "remotewm transfer show <id-prefix>"},
        {"transfer", "cancel", 1, 1, "remotewm transfer cancel <id-prefix>"},
        {"transfer", "confirm", 1, 1,
         "remotewm transfer confirm <id-prefix> [--deny]   (a cross-zone transfer waiting for you)"},
        {"transfer", "send", 2, -1,
         "remotewm transfer send <endpoint> <path>... [--window <id> --at x,y] [--auto-paste on|off] [--no-wait] "
         "[--timeout s]\n"
         "                 drop local files on a remote window (agent: native drop; RDP: clipboard + click + Ctrl+V)"},
        {"transfer", "relay", 2, 2,
         "remotewm transfer relay <endpoint> <source-transfer-id> [--window <id> --at x,y] [--no-wait]"},
        {"transfer", "accept", 1, 1,
         "remotewm transfer accept <id-prefix> [--no-wait]   (fetch files copied on an RDP endpoint)"},
        {"transfer", "drag-out", 2, 2,
         "remotewm transfer drag-out <endpoint> <window-id> [--at x,y]   (a remote drag in progress -> this computer)"},
    };
    return k;
}

Result<const CommandSpec*> findCommand(const QStringList& positionals) {
    if (positionals.isEmpty())
        return fail(ErrorCode::InvalidArgument, "missing command");
    const std::string group = positionals[0].toStdString();
    bool groupKnown = false;
    for (const auto& spec : commandTable()) {
        if (group != spec.group)
            continue;
        groupKnown = true;
        const bool single = spec.verb[0] == '\0';
        if (!single && (positionals.size() < 2 || positionals[1].toStdString() != spec.verb))
            continue;
        const int operands = static_cast<int>(positionals.size()) - (single ? 1 : 2);
        if (operands < spec.minOperands || (spec.maxOperands >= 0 && operands > spec.maxOperands))
            return fail(ErrorCode::InvalidArgument,
                        std::string(operands < spec.minOperands ? "missing argument" : "too many arguments") +
                            "; usage: " + spec.usage);
        return &spec;
    }
    if (!groupKnown)
        return fail(ErrorCode::InvalidArgument, "unknown command '" + group + "'");
    std::string verbs;
    for (const auto& spec : commandTable())
        if (group == spec.group)
            verbs += std::string(verbs.empty() ? "" : ", ") + spec.verb;
    return fail(ErrorCode::InvalidArgument,
                (positionals.size() < 2 ? "missing subcommand for '" + group + "'"
                                        : "unknown subcommand '" + group + " " + positionals[1].toStdString() + "'") +
                    " (expected one of: " + verbs + ")");
}

Result<std::size_t> resolveRef(const std::vector<RefCandidate>& candidates, const std::string& ref,
                               const std::string& what) {
    if (ref.empty())
        return fail(ErrorCode::NotFound, "empty " + what + " reference");
    const std::string lref = lower(ref);
    std::string hex;
    bool hexOnly = true;
    for (char ch : lref) {
        if (ch == '-')
            continue;
        if (!std::isxdigit(static_cast<unsigned char>(ch)))
            hexOnly = false;
        hex.push_back(ch);
    }
    unsigned slot = 0;
    if (lref.size() <= 2 && std::all_of(lref.begin(), lref.end(), [](unsigned char ch) { return std::isdigit(ch); }))
        slot = static_cast<unsigned>(std::stoul(lref));
    auto hexOf = [](const std::string& bytes) {
        std::string s = idStr(bytes);
        s.erase(std::remove(s.begin(), s.end(), '-'), s.end());
        return s;
    };
    const std::function<bool(const RefCandidate&)> tiers[] = {
        [&](const RefCandidate& c) { return hexOnly && hex.size() == 32 && hexOf(c.idBytes) == hex; },
        [&](const RefCandidate& c) { return !c.alias.empty() && lower(c.alias) == lref; },
        [&](const RefCandidate& c) { return !c.name.empty() && lower(c.name) == lref; },
        [&](const RefCandidate& c) { return slot != 0 && c.slot == slot; },
        [&](const RefCandidate& c) {
            return hexOnly && hex.size() >= 4 && hex.size() < 32 && hexOf(c.idBytes).starts_with(hex);
        },
    };
    for (const auto& tier : tiers) {
        std::vector<std::size_t> hits;
        for (std::size_t i = 0; i < candidates.size(); ++i)
            if (tier(candidates[i]))
                hits.push_back(i);
        if (hits.size() == 1)
            return hits[0];
        if (hits.size() > 1) {
            std::string names;
            for (auto i : hits) {
                const auto& c = candidates[i];
                names += (names.empty() ? "" : ", ") + (c.alias.empty() ? c.name : c.alias) + " (" +
                         idStr(c.idBytes).substr(0, 8) + ")";
            }
            return fail(ErrorCode::InvalidArgument, what + " reference '" + ref + "' is ambiguous: " + names);
        }
    }
    return fail(ErrorCode::NotFound, "no " + what + " matches '" + ref + "'");
}

std::string usageText() {
    std::string s = "Usage: remotewm [--socket path] [--json] <command> [options]\n\nCommands:\n";
    for (const auto& spec : commandTable())
        s += std::string("  ") + spec.usage + "\n";
    s += "  remotewm mcp    (MCP stdio bridge to an agent-enabled shell)\n";
    s += "\nGlobal options:\n"
         "  --json           stable machine-readable output\n"
         "  --socket <path>  core socket (default: $REMOTEWM_CORE_SOCKET or the per-user runtime dir)\n"
         "  --wait           wait for completion (connect/wake follow state events)\n"
         "  --timeout <s>    deadline for --wait / watch (default 30)\n"
         "\nReferences (<alias-or-id>) match alias, name, slot number, or a UUID prefix.\n"
         "Secrets are never accepted as arguments; see `remotewm credential set`.\n"
         "\nExit codes: 0 ok, 1 failure, 2 usage, 3 core not running, 4 rejected, 5 unsupported,\n"
         "            6 timeout, 7 not found, 8 ambiguous reference.\n";
    return s;
}

Io defaultIo() {
    Io io;
    io.out = &std::cout;
    io.err = &std::cerr;
    io.in = &std::cin;
    io.envSocket = qEnvironmentVariable("REMOTEWM_CORE_SOCKET");
#ifdef _WIN32
    io.stdinIsTty = [] { return ::_isatty(_fileno(stdin)) != 0; };
    // The console itself (CONIN$/CONOUT$), never redirected stdin: echo off, line input, UTF-16 read -> UTF-8.
    io.promptSecret = [](const std::string& prompt) -> Result<std::string> {
        HANDLE in =
            ::CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        HANDLE out = ::CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   0, nullptr);
        DWORD mode = 0;
        if (in == INVALID_HANDLE_VALUE || out == INVALID_HANDLE_VALUE || !::GetConsoleMode(in, &mode)) {
            if (in != INVALID_HANDLE_VALUE)
                ::CloseHandle(in);
            if (out != INVALID_HANDLE_VALUE)
                ::CloseHandle(out);
            return fail(ErrorCode::Unavailable, "no console for the secure prompt");
        }
        ::SetConsoleMode(in, (mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT)) | ENABLE_LINE_INPUT);
        const QString p = QString::fromStdString(prompt);
        DWORD n = 0;
        ::WriteConsoleW(out, reinterpret_cast<const wchar_t*>(p.utf16()), static_cast<DWORD>(p.size()), &n, nullptr);
        std::wstring line;
        wchar_t buf[256];
        for (;;) {
            DWORD got = 0;
            if (!::ReadConsoleW(in, buf, 256, &got, nullptr) || got == 0)
                break;
            line.append(buf, got);
            if (line.find(L'\n') != std::wstring::npos || line.find(L'\r') != std::wstring::npos)
                break;
        }
        ::SecureZeroMemory(buf, sizeof buf);
        ::SetConsoleMode(in, mode);
        ::WriteConsoleW(out, L"\r\n", 2, &n, nullptr);
        ::CloseHandle(in);
        ::CloseHandle(out);
        while (!line.empty() && (line.back() == L'\n' || line.back() == L'\r'))
            line.pop_back();
        std::string secret = QString::fromWCharArray(line.data(), static_cast<qsizetype>(line.size())).toStdString();
        ::SecureZeroMemory(line.data(), line.size() * sizeof(wchar_t));
        return secret;
    };
#else
    io.stdinIsTty = [] { return ::isatty(STDIN_FILENO) == 1; };
    io.promptSecret = [](const std::string& prompt) -> Result<std::string> {
        FILE* tty = std::fopen("/dev/tty", "r+");
        if (!tty)
            return fail(ErrorCode::Unavailable, "no controlling terminal for the secure prompt");
        const int fd = fileno(tty);
        termios old{};
        if (tcgetattr(fd, &old) != 0) {
            std::fclose(tty);
            return fail(ErrorCode::Unavailable, "cannot configure the terminal");
        }
        termios noEcho = old;
        noEcho.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        noEcho.c_lflag |= ECHONL;
        tcsetattr(fd, TCSAFLUSH, &noEcho);
        std::fputs(prompt.c_str(), tty);
        std::fflush(tty);
        std::string secret;
        for (int ch; (ch = std::fgetc(tty)) != EOF && ch != '\n';)
            secret.push_back(static_cast<char>(ch));
        tcsetattr(fd, TCSAFLUSH, &old);
        std::fclose(tty);
        return secret;
    };
#endif
    return io;
}

int run(const QStringList& args, Io& io) {
    if (args == QStringList{"mcp"})
        return serveMcp(io);
    // Best effort: honour --json for error reporting even when parsing fails.
    const bool jsonHint = args.contains("--json");
    auto report = [&](const Failure& f, bool json) {
        *io.err << "remotewm: " << f.message << '\n';
        if (f.exit == kExitUsage)
            *io.err << "Try `remotewm --help`.\n";
        if (json)
            *io.out << dump(QJsonObject{
                           {"error",
                            QJsonObject{{"code", qs(f.code)}, {"message", qs(f.message)}, {"exit_code", f.exit}}}})
                    << '\n';
        return f.exit;
    };
    auto parsed = parseArgs(args);
    if (!parsed)
        return report(Failure{kExitUsage, "usage", parsed.error().message}, jsonHint);
    if (parsed->has("version")) {
        *io.out << "remotewm " << kCliVersion << '\n';
        return kExitOk;
    }
    if (parsed->has("help") || parsed->positionals.value(0) == "help") {
        *io.out << usageText();
        return kExitOk;
    }
    if (parsed->positionals.isEmpty()) {
        *io.err << usageText();
        return kExitUsage;
    }
    auto spec = findCommand(parsed->positionals);
    if (!spec)
        return report(Failure{kExitUsage, "usage", spec.error().message}, jsonHint);
    Ctx ctx{*parsed, io, parsed->has("json"), nullptr};
    auto result = dispatch(ctx, **spec);
    io.out->flush();
    if (!result)
        return report(result.error(), ctx.json);
    return kExitOk;
}

}  // namespace remotewm::cli
