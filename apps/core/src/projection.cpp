// Virtual desktop projection through the endpoint's companion (UC-113; design §5.15, §8.13,
// §9.7, §14.8, §37.11; ADR 0008).
//
//   ListVirtualDesktops      companion capabilities + descriptors per endpoint, cached with the
//                            time they were last observed
//   UpsertProjection         defines a projection (no endpoint contact)
//   projection.publish       define (if needed) + start:
//                              re-enumerate -> re-prove the source (never a fallback) ->
//                              Client::startProjection -> Client::openTunnel(projectionRfb) ->
//                              ordinary remotewm-vnc-worker against 127.0.0.1:<tunnel port>, the
//                              returned one-time password as its only credential
//   projection.stop          closes the transport only (destroy=true + confirm=true also asks the
//                            companion to destroy the virtual output)
//   projection.focus         focuses the projection's session like any other session
//
// The transport session is an ordinary SessionRt tagged with the projection id, so tiles,
// focus, shield, visibility tiers and input routing apply unchanged. The session itself never
// reconnects (a tunnel and its password are single-use, and §14.8 demands revalidation first):
// a projection whose transport was lost goes STALE and core runs the whole publish sequence
// again by itself, a bounded number of times with backoff (Options::projectionReattach*):
//   companion unreachable            -> stays STALE, next attempt; gives up after the last one
//   source cannot be proven any more -> UNBOUND (never "the desktop that is there now")
//   attaching would change the endpoint's physical console (active-only)
//                                    -> READY + ready_but_inactive: the user must confirm
//   permission / mode problems       -> the state an explicit publish would report
// At core shutdown every attached projection is detached on its companion (transport only).
// The one-time password lives in a SecureBuffer until the worker asks for it; it never reaches
// the vault, SQLite, a log or an event.
// Blocking companion calls run on network::AsyncRunner; a per-projection epoch discards the
// result of a start that was superseded by a stop / delete in the meantime.
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <algorithm>
#include <condition_variable>
#include <mutex>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/frame/frame_ring.h"  // must precede Qt headers (member named `slots`)
#include "remotewm/projection/identity.h"
#include "remotewm/projection/state_machine.h"

namespace remotewm::core {

using session::SessionEvent;
using session::SessionState;
namespace cc = companion_client;
namespace pj = projection;

namespace {
const char* kLog = "core.projection";

v1::ErrorCode protoCode(ErrorCode c) {
    return static_cast<v1::ErrorCode>(static_cast<int>(c) + 1);
}

std::string lowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
std::string arg(const std::map<std::string, std::string>& a, const char* key) {
    auto it = a.find(key);
    return it == a.end() ? std::string() : it->second;
}
bool truthy(const std::string& v) {
    return v == "true" || v == "1" || v == "yes";
}

std::string cleanText(const std::string& in, std::size_t max = 256) {
    std::string out;
    for (unsigned char c : in) {
        if (out.size() >= max)
            break;
        if (c >= 0x20 && c != 0x7f)
            out.push_back(static_cast<char>(c));
    }
    return out;
}

const char* modeLabel(pj::DesktopProjectionMode m) {
    switch (m) {
        case pj::DesktopProjectionMode::Independent:
            return "Independent";
        case pj::DesktopProjectionMode::ActiveOnly:
            return "Active-only";
        case pj::DesktopProjectionMode::DedicatedVirtualOutput:
            return "Dedicated virtual output";
        default:
            return "Unsupported";
    }
}
v1::DesktopProjectionMode protoMode(pj::DesktopProjectionMode m) {
    return static_cast<v1::DesktopProjectionMode>(static_cast<int>(m));
}
pj::DesktopProjectionMode libMode(v1::DesktopProjectionMode m) {
    return m >= v1::DESKTOP_PROJECTION_MODE_ACTIVE_ONLY && m <= v1::DESKTOP_PROJECTION_MODE_DEDICATED_VIRTUAL_OUTPUT
               ? static_cast<pj::DesktopProjectionMode>(static_cast<int>(m))
               : pj::DesktopProjectionMode::Unsupported;
}
v1::IdentityStability protoStability(pj::IdentityStability s) {
    switch (s) {
        case pj::IdentityStability::CompanionMarker:
            return v1::IDENTITY_STABILITY_COMPANION_MARKER;
        case pj::IdentityStability::AcrossReconnect:
            return v1::IDENTITY_STABILITY_ACROSS_RECONNECT;
        case pj::IdentityStability::AcrossReboot:
            return v1::IDENTITY_STABILITY_ACROSS_REBOOT;
        default:
            return v1::IDENTITY_STABILITY_NONE;
    }
}

v1::VirtualDesktop toProtoDesktop(const pj::VirtualDesktopDescriptor& d, const std::string& endpointKey,
                                  std::int64_t nowMs) {
    v1::VirtualDesktop out;
    out.set_id(d.id.value.toBytes());
    out.set_endpoint_id(endpointKey);
    out.set_provider_id(cleanText(d.providerStableId.empty() ? d.companionMarker : d.providerStableId));
    out.set_display_name(cleanText(d.displayName));
    out.set_provider(cleanText(d.provider, 64));
    out.set_ordinal_hint(d.ordinalHint);
    out.set_active(d.active.value_or(false));
    out.set_mode(protoMode(d.mode));
    out.set_changes_physical_console(d.changesPhysicalConsole);
    out.set_multiple_simultaneous(d.supportsMultipleProjections);
    out.set_permission_state(pj::toString(d.permission));
    out.set_identity_stability(protoStability(d.identityStability));
    out.set_last_observed_unix_ms(nowMs);
    const bool needsPermission =
        d.permission == pj::PermissionState::Required || d.permission == pj::PermissionState::Denied;
    out.set_mode_label(needsPermission ? "Permission required" : modeLabel(d.mode));
    return out;
}

// What one enumeration of one endpoint's companion returned (built on the runner thread).
struct Enumeration {
    Result<cc::ProjectionCapabilityReport> report = fail(ErrorCode::Cancelled, "not run");
    Result<std::vector<pj::VirtualDesktopDescriptor>> desktops = fail(ErrorCode::Cancelled, "not run");
};
Enumeration enumerate(cc::Client& client) {
    Enumeration e;
    e.report = client.projectionCapabilities();
    if (e.report && e.report->enumeratePermission == pj::PermissionState::Granted &&
        e.report->capabilities.bestMode != pj::DesktopProjectionMode::Unsupported)
        e.desktops = client.listDesktops();
    else if (e.report)
        e.desktops = std::vector<pj::VirtualDesktopDescriptor>{};
    return e;
}
}  // namespace

// ---------------------------------------------------------------- persistence

void Core::loadProjections() {
    for (auto& [k, pr] : projections_)
        pr->tunnel.reset();
    projections_.clear();
    auto rows = store_->projections.list();
    if (!rows) {
        log::warn(kLog, "projection.load_failed", {{"reason", rows.error().message}});
        return;
    }
    for (const auto& r : *rows) {
        auto pr = std::make_unique<ProjectionRt>();
        if (!persist::fromJson(r.displayPolicyJson, &pr->p))
            continue;
        pr->key = r.id.value.toBytes();
        pr->p.set_id(pr->key);
        pr->p.set_endpoint_id(r.endpointId.value.toBytes());
        pr->p.clear_session_id();
        pr->p.clear_surface_id();
        pr->p.clear_last_error();
        // §14.8: nothing is live after a restart, and nothing is activated to recover a frame.
        pr->p.set_state(v1::PROJECTION_STATE_UNAVAILABLE);
        pr->p.set_state_detail("not started since remotewm-core started; publish to revalidate the source and attach");
        projections_[pr->key] = std::move(pr);
    }
}

Status Core::saveProjection(const ProjectionRt& pr) {
    v1::Projection stored = pr.p;
    stored.clear_session_id();
    stored.clear_surface_id();
    stored.clear_last_error();
    stored.clear_state();
    stored.clear_state_detail();
    stored.clear_virtual_desktop_id();  // an enumeration handle, not an identity
    stored.clear_ready_but_inactive();
    stored.clear_reattach_attempt();
    stored.clear_reattach_max_attempts();
    storage::ProjectionRecord r;
    r.id = persist::idFromBytes<ProjectionId>(pr.key);
    r.endpointId = persist::idFromBytes<EndpointId>(pr.p.endpoint_id());
    r.displayName = pr.p.alias();
    r.alias = pr.p.alias();
    if (!pr.p.provider_id().empty())
        r.providerSourceId = pr.p.provider_id();
    r.sourceSelectorJson =
        QJsonDocument(QJsonObject{{"provider", QString::fromStdString(pr.p.provider())},
                                  {"provider_stable_id", QString::fromStdString(pr.p.provider_id())},
                                  {"companion_marker", QString::fromStdString(pr.p.companion_marker())},
                                  {"display_name", QString::fromStdString(pr.p.source_name())}})
            .toJson(QJsonDocument::Compact)
            .toStdString();
    r.requestedMode = static_cast<std::int32_t>(pr.p.requested_mode());
    if (pr.p.negotiated_mode() != v1::DESKTOP_PROJECTION_MODE_UNSUPPORTED)
        r.negotiatedMode = static_cast<std::int32_t>(pr.p.negotiated_mode());
    r.displayPolicyJson = persist::toJson(stored);
    r.state = 0;
    return store_->projections.upsert(r);
}

// ---------------------------------------------------------------- lookups and events

ProjectionRt* Core::projectionByKey(const std::string& key) {
    auto it = projections_.find(key);
    return it == projections_.end() ? nullptr : it->second.get();
}

ProjectionRt* Core::projectionByRef(const std::string& ref) {
    if (ref.empty()) {  // the focused projection, if any
        auto* s = sessionByKey(focused_);
        return s && !s->projectionKey.empty() ? projectionByKey(s->projectionKey) : nullptr;
    }
    if (auto u = Uuid::parse(ref))
        if (auto* p = projectionByKey(u->toBytes()))
            return p;
    ProjectionRt* found = nullptr;
    for (auto& [k, pr] : projections_) {
        if (lowerCopy(pr->p.alias()) != lowerCopy(ref))
            continue;
        if (found)
            return nullptr;  // ambiguous
        found = pr.get();
    }
    return found;
}

v1::Projection Core::toProto(const ProjectionRt& pr) const {
    v1::Projection out = pr.p;
    out.set_session_id(pr.sessionKey);
    out.clear_surface_id();
    if (auto it = sessions_.find(pr.sessionKey); it != sessions_.end() && !it->second->surfaces.empty())
        out.set_surface_id(it->second->surfaces.begin()->first);
    if (auto e = endpoints_.find(pr.p.endpoint_id()); e != endpoints_.end())
        out.set_trust_zone(e->second.trust_zone());
    out.set_transport(v1::PROTOCOL_COMPANION_RFB);
    out.set_reattach_attempt(pr.reattaching ? pr.reattachAttempt : 0);
    out.set_reattach_max_attempts(static_cast<std::uint32_t>(std::max(0, options_.projectionReattachAttempts)));
    return out;
}

void Core::publishProjection(const ProjectionRt& pr, bool removed) {
    v1::StateEvent ev;
    *ev.mutable_projection_changed()->mutable_projection() = toProto(pr);
    ev.mutable_projection_changed()->set_removed(removed);
    broadcast(std::move(ev));
}

void Core::setProjectionState(ProjectionRt& pr, v1::ProjectionState state, const std::string& detail,
                              const Error* error, bool readyButInactive) {
    const auto previous = pr.p.state();
    pr.p.set_state(state);
    pr.p.set_ready_but_inactive(readyButInactive && state == v1::PROJECTION_STATE_READY);
    // An automatic re-attach round only lives in STALE (waiting / revalidating) and STARTING
    // (attaching); every other state ends it.
    if (state != v1::PROJECTION_STATE_STALE && state != v1::PROJECTION_STATE_STARTING) {
        ++pr.reattachSeq;
        pr.reattaching = false;
        pr.reattachAttempt = 0;
    }
    pr.p.set_state_detail(cleanText(detail, 512));
    if (error) {
        pr.p.mutable_last_error()->set_code(protoCode(error->code));
        pr.p.mutable_last_error()->set_message(cleanText(error->message, 512));
    } else if (state == v1::PROJECTION_STATE_LIVE || state == v1::PROJECTION_STATE_STARTING ||
               state == v1::PROJECTION_STATE_STOPPED) {
        pr.p.clear_last_error();
    }
    if (previous != state) {
        log::info(kLog, "projection.state_changed",
                  {{"projection", persist::idFromBytes<ProjectionId>(pr.key).toString()},
                   {"from", v1::ProjectionState_Name(previous)},
                   {"to", v1::ProjectionState_Name(state)}});
        count("projection_state_changes");
        if (state == v1::PROJECTION_STATE_LIVE)
            audit(storage::AuditEventType::ProjectionStart, "projection.started", pr.p.endpoint_id(), pr.sessionKey,
                  {{"mode", v1::DesktopProjectionMode_Name(pr.p.negotiated_mode())}});
        else if (state == v1::PROJECTION_STATE_STOPPED)
            audit(storage::AuditEventType::ProjectionStop, "projection.stopped", pr.p.endpoint_id(), pr.sessionKey);
        else if (state == v1::PROJECTION_STATE_ERROR || state == v1::PROJECTION_STATE_UNBOUND ||
                 state == v1::PROJECTION_STATE_STALE)
            audit(storage::AuditEventType::ProjectionFailure, "projection.failed", pr.p.endpoint_id(), pr.sessionKey,
                  {{"state", v1::ProjectionState_Name(state)}, {"reason", cleanText(detail, 200)}});
    }
    publishProjection(pr);
}

// ---------------------------------------------------------------- enumeration (ListVirtualDesktops)

void Core::fillDesktopSummary(const std::string& endpointKey, v1::EndpointVirtualDesktops* out) const {
    out->set_endpoint_id(endpointKey);
    auto it = desktopCache_.find(endpointKey);
    if (it != desktopCache_.end()) {
        *out = it->second.summary;
        return;
    }
    const auto comp = companionForEndpoint(endpointKey);
    out->set_unsupported_reason(
        comp ? "the endpoint's companion has not been queried yet"
             : "no companion is associated with this endpoint; virtual desktop projection requires one");
    out->set_enumerate_permission("unknown");
    out->set_project_permission("unknown");
    out->set_manage_permission("unknown");
    out->set_best_mode_label("Unsupported");
    out->mutable_capabilities()->set_requires_companion(true);
}

void Core::listVirtualDesktops(ClientState& c, std::uint64_t requestId, const v1::ListVirtualDesktopsRequest& req) {
    std::vector<std::string> targets;
    if (!req.endpoint_id().empty()) {
        if (!endpoints_.count(req.endpoint_id()))
            return sendError(c, requestId, Error{ErrorCode::NotFound, "no such endpoint"});
        targets.push_back(req.endpoint_id());
    } else {
        for (const auto& [k, e] : endpoints_)
            if (companionForEndpoint(k))
                targets.push_back(k);
    }
    struct Fetch {
        std::string endpointKey;
        cc::Client client;
        Enumeration result;
    };
    auto fetches = std::make_shared<std::vector<Fetch>>();
    for (const auto& k : targets) {
        const auto comp = companionForEndpoint(k);
        if (!comp || !companions_)
            continue;
        if (!req.refresh() && desktopCache_.count(k))
            continue;
        fetches->push_back(Fetch{k, companionClient(*comp), {}});
    }
    const bool single = !req.endpoint_id().empty();
    const std::uint64_t serial = c.serial;
    auto respond = [this, targets, single, serial, requestId](const std::set<std::string>& refreshed) {
        auto* client = clientBySerial(serial);
        if (!client)
            return;
        v1::Response r;
        r.set_request_id(requestId);
        auto* out = r.mutable_list_virtual_desktops();
        for (const auto& k : targets) {
            auto* summary = out->add_endpoints();
            fillDesktopSummary(k, summary);
            summary->set_from_cache(!refreshed.count(k) && desktopCache_.count(k) > 0);
            if (auto it = desktopCache_.find(k); it != desktopCache_.end())
                for (const auto& d : it->second.desktops)
                    *out->add_desktops() = d;
            if (single)
                *out->mutable_capabilities() = summary->capabilities();
        }
        sendResponse(*client, std::move(r));
    };
    if (fetches->empty())
        return respond({});
    auto st = runAsync(
        [fetches] {
            for (auto& f : *fetches)
                f.result = enumerate(f.client);
        },
        [this, fetches, respond] {
            std::set<std::string> refreshed;
            for (auto& f : *fetches) {
                if (!endpoints_.count(f.endpointKey))
                    continue;
                adoptEnumeration(f.endpointKey, f.result.report, f.result.desktops);
                refreshed.insert(f.endpointKey);
                if (f.result.report)
                    kickStaleProjections(f.endpointKey);  // the companion answers again
            }
            respond(refreshed);
        });
    if (!st)
        sendError(c, requestId, st.error());
}

// Stores what the companion answered. A failed enumeration keeps the previously observed
// desktops (with their old timestamps) and records the error next to them.
void Core::adoptEnumeration(const std::string& endpointKey, const Result<cc::ProjectionCapabilityReport>& report,
                            const Result<std::vector<pj::VirtualDesktopDescriptor>>& desktops) {
    auto& entry = desktopCache_[endpointKey];
    auto& s = entry.summary;
    s.set_endpoint_id(endpointKey);
    s.clear_error();
    count("projection_enumerations");
    if (!report) {
        s.mutable_error()->set_code(protoCode(report.error().code));
        s.mutable_error()->set_message(cleanText(report.error().message));
        if (s.observed_unix_ms() == 0) {
            s.set_unsupported_reason("companion not reachable: " + cleanText(report.error().message));
            s.set_enumerate_permission("unknown");
            s.set_project_permission("unknown");
            s.set_manage_permission("unknown");
            s.set_best_mode_label("Unsupported");
        }
        return;
    }
    const auto now = persist::nowMs();
    const auto& caps = report->capabilities;
    s.set_provider(cleanText(report->provider, 64));
    s.set_enumerate_permission(pj::toString(report->enumeratePermission));
    s.set_project_permission(pj::toString(report->projectPermission));
    s.set_manage_permission(pj::toString(report->managePermission));
    s.set_observed_unix_ms(now);
    s.set_unsupported_reason(cleanText(caps.unsupportedReason));
    const bool needsPermission = report->enumeratePermission != pj::PermissionState::Granted;
    s.set_best_mode_label(
        caps.bestMode == pj::DesktopProjectionMode::Unsupported
            ? (needsPermission && caps.unsupportedReason.empty() ? "Permission required" : "Unsupported")
            : modeLabel(caps.bestMode));
    auto* vc = s.mutable_capabilities();
    vc->Clear();
    vc->set_enumerate(caps.canEnumerate && !needsPermission);
    if (caps.bestMode != pj::DesktopProjectionMode::Unsupported)
        vc->add_projection_modes(protoMode(caps.bestMode));
    vc->set_multiple_simultaneous(caps.simultaneousProjectionLimit != 1);
    vc->set_stable_identity(protoStability(caps.identityQuality));
    vc->set_requires_companion(true);
    vc->set_changes_physical_console(caps.changesPhysicalConsole);
    vc->set_max_simultaneous(caps.simultaneousProjectionLimit);
    vc->set_input_isolation(caps.inputIsolation);
    if (!desktops) {
        s.mutable_error()->set_code(protoCode(desktops.error().code));
        s.mutable_error()->set_message(cleanText(desktops.error().message));
        return;
    }
    entry.descriptors = *desktops;
    entry.desktops.clear();
    for (const auto& d : *desktops)
        entry.desktops.push_back(toProtoDesktop(d, endpointKey, now));
}

// ---------------------------------------------------------------- definitions

Result<v1::Projection> Core::upsertProjection(v1::Projection in) {
    const bool create = persist::idFromBytes<ProjectionId>(in.id()).isNil();
    ProjectionRt* existing = create ? nullptr : projectionByKey(in.id());
    if (!create && !existing)
        return fail(ErrorCode::NotFound, "no such projection");
    const std::string endpointKey = create ? in.endpoint_id() : existing->p.endpoint_id();
    auto eit = endpoints_.find(endpointKey);
    if (eit == endpoints_.end())
        return fail(ErrorCode::InvalidArgument, "projection needs an existing endpoint");
    if (in.canonical_size().width() > pj::kMaxProjectionDimension ||
        in.canonical_size().height() > pj::kMaxProjectionDimension)
        return fail(ErrorCode::InvalidArgument, "canonical size out of range");
    std::string alias = cleanText(in.alias(), 128);

    v1::Projection p = create ? v1::Projection{} : existing->p;
    if (create) {
        // The source must be named by something that can be proven again later: the handle of
        // a desktop from the latest enumeration, or a stable provider id / companion marker.
        // A display name or an ordinal is never an identity (VDESK-004/005).
        const pj::VirtualDesktopDescriptor* desc = nullptr;
        if (auto cit = desktopCache_.find(endpointKey); cit != desktopCache_.end())
            for (const auto& d : cit->second.descriptors) {
                if (!in.virtual_desktop_id().empty() && d.id.value.toBytes() == in.virtual_desktop_id())
                    desc = &d;
                if (in.virtual_desktop_id().empty() && !in.provider_id().empty() &&
                    (d.providerStableId == in.provider_id() || d.companionMarker == in.provider_id()))
                    desc = &d;
                if (in.virtual_desktop_id().empty() && in.provider_id().empty() && !in.companion_marker().empty() &&
                    d.companionMarker == in.companion_marker())
                    desc = &d;
            }
        if (!in.virtual_desktop_id().empty() && !desc)
            return fail(ErrorCode::NotFound,
                        "unknown virtual desktop; list the endpoint's desktops first (ListVirtualDesktops / `remotewm "
                        "endpoint desktops`)");
        if (desc) {
            const auto sel = pj::SourceSelector::fromDescriptor(*desc);
            p.set_provider(cleanText(sel.provider, 64));
            p.set_provider_id(sel.providerStableId);
            p.set_companion_marker(sel.companionMarker);
            p.set_source_name(cleanText(sel.displayName));
            p.set_virtual_desktop_id(desc->id.value.toBytes());
            p.set_changes_physical_console(desc->changesPhysicalConsole);
            if (sel.providerStableId.empty() && sel.companionMarker.empty())
                return fail(
                    ErrorCode::Unsupported,
                    "this desktop has no stable identity; it cannot be published (it could not be re-proven later)");
        } else {
            if (in.provider_id().empty() && in.companion_marker().empty())
                return fail(ErrorCode::InvalidArgument,
                            "projection source needs virtual_desktop_id, provider_id or companion_marker; names and "
                            "ordinals are not identities");
            p.set_provider(cleanText(in.provider(), 64));
            p.set_provider_id(in.provider_id().substr(0, 256));
            p.set_companion_marker(in.companion_marker().substr(0, 256));
            p.set_source_name(cleanText(in.source_name()));
        }
        for (const auto& [k, other] : projections_)
            if (other->p.endpoint_id() == endpointKey && other->p.provider_id() == p.provider_id() &&
                other->p.companion_marker() == p.companion_marker())
                return fail(ErrorCode::AlreadyExists,
                            "this desktop is already published as '" + other->p.alias() + "'");
        p.set_id(ProjectionId::generate().value.toBytes());
        p.set_endpoint_id(endpointKey);
        p.set_rebind_policy("stable_id_or_marker");
        if (alias.empty())
            alias = eit->second.display_name() + " / " + (p.source_name().empty() ? "desktop" : p.source_name());
    }
    if (!alias.empty()) {
        for (const auto& [k, other] : projections_)
            if (k != p.id() && lowerCopy(other->p.alias()) == lowerCopy(alias))
                return fail(ErrorCode::AlreadyExists, "a projection named '" + alias + "' already exists");
        p.set_alias(alias);
    }
    if (create || in.requested_mode() != v1::DESKTOP_PROJECTION_MODE_UNSUPPORTED)
        p.set_requested_mode(in.requested_mode());
    if (in.canonical_size().width() != 0 && in.canonical_size().height() != 0)
        *p.mutable_canonical_size() = in.canonical_size();
    else if (create) {
        p.mutable_canonical_size()->set_width(1920);
        p.mutable_canonical_size()->set_height(1080);
    }
    p.set_scale_percent(in.scale_percent() ? std::min<std::uint32_t>(in.scale_percent(), 400)
                                           : (create ? 100 : p.scale_percent()));
    p.set_view_only(in.view_only());

    if (create) {
        auto pr = std::make_unique<ProjectionRt>();
        pr->key = p.id();
        pr->p = p;
        const auto comp = companionForEndpoint(endpointKey);
        const bool allowed = comp && comp->record.has(cc::Scope::VirtualDesktopProject);
        pr->p.set_state(!comp     ? v1::PROJECTION_STATE_UNAVAILABLE
                        : allowed ? v1::PROJECTION_STATE_READY
                                  : v1::PROJECTION_STATE_PERMISSION_REQUIRED);
        pr->p.set_state_detail(!comp     ? "no companion is associated with the endpoint"
                               : allowed ? "defined; not started"
                                         : "the companion did not grant vdesktop.project to this controller");
        if (auto st = saveProjection(*pr); !st)
            return std::unexpected(st.error());
        existing = pr.get();
        projections_[pr->key] = std::move(pr);
        count("projections_defined");
    } else {
        existing->p = p;
        if (auto st = saveProjection(*existing); !st)
            return std::unexpected(st.error());
    }
    publishProjection(*existing);
    return toProto(*existing);
}

Status Core::deleteProjection(const std::string& key) {
    auto it = projections_.find(key);
    if (it == projections_.end())
        return fail(ErrorCode::NotFound, "no such projection");
    ProjectionRt& pr = *it->second;
    stopProjection(pr, false, "deleted");  // transport only: the endpoint desktop is never touched by a delete
    const std::string sessionKey = pr.sessionKey;
    pr.sessionKey.clear();
    if (!sessionKey.empty())
        removeSession(sessionKey);
    (void)store_->projections.remove(persist::idFromBytes<ProjectionId>(key));
    publishProjection(pr, true);
    projections_.erase(it);
    return {};
}

// ---------------------------------------------------------------- start

Status Core::startProjection(ProjectionRt& pr, bool confirm, ResultMap* result, bool reattach) {
    if (stopped_)
        return fail(ErrorCode::Unavailable, "core is stopping");
    if (shieldActive())
        return fail(ErrorCode::Locked, "shield is active");
    if (!reattach) {  // an explicit publish supersedes the automatic round
        ++pr.reattachSeq;
        pr.reattaching = false;
        pr.reattachAttempt = 0;
    }
    if (pr.p.state() == v1::PROJECTION_STATE_STARTING)
        return fail(ErrorCode::AlreadyExists, "projection is already starting");
    if (pr.p.state() == v1::PROJECTION_STATE_LIVE || pr.p.state() == v1::PROJECTION_STATE_SUSPENDED) {
        (*result)["projection"] = persist::idFromBytes<ProjectionId>(pr.key).toString();
        (*result)["status"] = "live";
        return {};
    }
    const std::string endpointKey = pr.p.endpoint_id();
    const auto comp = companionForEndpoint(endpointKey);
    if (!comp || !companions_) {
        setProjectionState(pr, v1::PROJECTION_STATE_UNAVAILABLE, "no companion is associated with the endpoint");
        return fail(ErrorCode::Unavailable,
                    "the endpoint has no enrolled companion; virtual desktop projection requires one");
    }
    if (!comp->record.has(cc::Scope::VirtualDesktopProject)) {
        setProjectionState(pr, v1::PROJECTION_STATE_PERMISSION_REQUIRED,
                           "the companion did not grant vdesktop.project to this controller");
        return fail(ErrorCode::PermissionDenied,
                    "permission required: companion '" + comp->name +
                        "' did not grant vdesktop.project; re-enrol with a code created by "
                        "`remotewm-companion enrol-code --scopes health,projection`");
    }
    // VDESK-006: changing what the endpoint's physical console shows needs the user's explicit
    // confirmation, before anything is asked of the endpoint.
    const bool activeOnly =
        pr.p.requested_mode() == v1::DESKTOP_PROJECTION_MODE_ACTIVE_ONLY || pr.p.changes_physical_console();
    if (activeOnly && !confirm &&
        !reattach)  // the automatic path re-proves the source first, then reports ReadyButInactive
        return fail(ErrorCode::PermissionDenied,
                    "this projection switches the endpoint's active desktop (active-only): pass confirm=true to accept "
                    "the local console impact");

    struct Job {
        cc::Client client;
        pj::SourceSelector selector;
        std::string handle;  // enumeration handle chosen at publish time ("" = selector only)
        cc::StartProjectionRequest request;
        bool confirm = false;
        // results
        Enumeration enumeration{};
        v1::ProjectionState failState = v1::PROJECTION_STATE_ERROR;
        Error error{ErrorCode::Cancelled, "not run"};
        bool ok = false;
        bool inactive = false;  // the source is there, but attaching needs the user's confirmation
        std::optional<pj::VirtualDesktopDescriptor> source{};
        std::optional<cc::StartedProjection> started{};
        std::unique_ptr<cc::Tunnel> tunnel{};
    };
    auto job = std::make_shared<Job>(Job{companionClient(*comp, options_.relayTimeoutMs), {}, {}, {}});
    job->selector.provider = pr.p.provider();
    job->selector.providerStableId = pr.p.provider_id();
    job->selector.companionMarker = pr.p.companion_marker();
    job->selector.displayName = pr.p.source_name();
    job->handle = pr.p.virtual_desktop_id();
    job->request.projection = persist::idFromBytes<ProjectionId>(pr.key);
    job->request.canonicalSize = pj::PixelSize{pr.p.canonical_size().width(), pr.p.canonical_size().height()};
    job->request.requestedMode = libMode(pr.p.requested_mode());
    job->request.viewOnly = pr.p.view_only();
    job->confirm = confirm;

    const std::uint64_t epoch = ++pr.epoch;
    const std::string key = pr.key;
    QPointer<Core> self(this);
    auto onClosed = [self, key, epoch](const cc::TunnelClosed& closed) {
        // Tunnel thread. Core outlives every tunnel (stop() closes them and joins).
        const std::string reason = cc::toString(closed.reason);
        QMetaObject::invokeMethod(
            qApp,
            [self, key, epoch, reason] {
                if (self && !self->stopped_)
                    self->projectionTunnelClosed(key, epoch, reason);
            },
            Qt::QueuedConnection);
    };
    auto st = runAsync(
        [job, onClosed] {
            auto failWith = [&](v1::ProjectionState state, Error e) {
                job->failState = state;
                job->error = std::move(e);
            };
            auto classify = [&](const Error& e) {
                if (e.code == ErrorCode::PermissionDenied && cc::isPermissionRequired(e))
                    return v1::PROJECTION_STATE_PERMISSION_REQUIRED;
                if (e.code == ErrorCode::Unavailable || e.code == ErrorCode::Timeout ||
                    e.code == ErrorCode::Unsupported || e.code == ErrorCode::IdentityMismatch ||
                    e.code == ErrorCode::Unauthenticated)
                    return v1::PROJECTION_STATE_UNAVAILABLE;
                return v1::PROJECTION_STATE_ERROR;
            };
            // 1. Revalidate: companion identity (pinned TLS), capability, permission, source.
            job->enumeration = enumerate(job->client);
            if (!job->enumeration.report)
                return failWith(classify(job->enumeration.report.error()), job->enumeration.report.error());
            if (job->enumeration.report->projectPermission != pj::PermissionState::Granted)
                return failWith(v1::PROJECTION_STATE_PERMISSION_REQUIRED,
                                Error{ErrorCode::PermissionDenied, "the companion no longer grants vdesktop.project"});
            if (!job->enumeration.desktops)
                return failWith(classify(job->enumeration.desktops.error()), job->enumeration.desktops.error());
            const auto& all = *job->enumeration.desktops;
            // 2. Prove the source. The handle of the enumeration the user chose from is accepted
            //    only if the selector still matches it; otherwise only a unique stable id /
            //    marker binds. Never the active desktop, never an ordinal, never a name.
            auto bound = pj::resolveSource(job->selector, all, pj::RebindPolicy::StableIdOrMarker);
            if (bound.outcome != pj::RebindOutcome::Bound || !bound.descriptor)
                return failWith(v1::PROJECTION_STATE_UNBOUND,
                                Error{ErrorCode::NotFound,
                                      "source desktop cannot be proven: " +
                                          (bound.reason.empty() ? std::string("no unique match") : bound.reason)});
            job->source = *bound.descriptor;
            const auto& d = *job->source;
            if (d.permission == pj::PermissionState::Required || d.permission == pj::PermissionState::Denied)
                return failWith(
                    v1::PROJECTION_STATE_PERMISSION_REQUIRED,
                    Error{ErrorCode::PermissionDenied, "the endpoint requires permission for this desktop"});
            if (d.mode == pj::DesktopProjectionMode::Unsupported)
                return failWith(v1::PROJECTION_STATE_UNAVAILABLE,
                                Error{ErrorCode::Unsupported, "the provider cannot project this desktop"});
            // 3. Mode honesty: the requested mode is never downgraded (or silently changed).
            if (job->request.requestedMode != pj::DesktopProjectionMode::Unsupported &&
                job->request.requestedMode != d.mode)
                return failWith(v1::PROJECTION_STATE_ERROR,
                                Error{ErrorCode::Unsupported,
                                      std::string("requested mode ") + pj::toString(job->request.requestedMode) +
                                          " is not what the source offers (" + pj::toString(d.mode) +
                                          "); modes are never substituted"});
            job->inactive =
                (d.changesPhysicalConsole || d.mode == pj::DesktopProjectionMode::ActiveOnly) && !job->confirm;
            if (job->inactive)
                return failWith(v1::PROJECTION_STATE_READY, Error{ErrorCode::PermissionDenied,
                                                                  "active-only source: confirm=true is required before "
                                                                  "the endpoint's active desktop is changed"});
            // 4. Start + tunnel.
            job->request.source = d.id;
            job->request.confirmConsoleImpact = job->confirm;
            auto started = job->client.startProjection(job->request);
            if (!started)
                return failWith(cc::isConfirmationRequired(started.error()) ? v1::PROJECTION_STATE_READY
                                                                            : classify(started.error()),
                                started.error());
            job->started.emplace(std::move(*started));
            cc::TunnelOptions to;
            to.acceptTimeout = std::chrono::seconds(30);
            to.onClosed = onClosed;
            auto tunnel =
                job->client.openTunnel(cc::TunnelTarget::projectionRfb(job->started->projection), std::move(to));
            if (!tunnel) {
                (void)job->client.stopProjection(job->started->projection);  // transport only
                job->started.reset();
                return failWith(classify(tunnel.error()), tunnel.error());
            }
            job->tunnel = std::move(*tunnel);
            job->ok = true;
        },
        [this, job, key, epoch, endpointKey, reattach] {
            if (endpoints_.count(endpointKey))
                adoptEnumeration(endpointKey, job->enumeration.report, job->enumeration.desktops);
            auto* live = projectionByKey(key);
            if (!live || live->epoch != epoch) {  // stopped / deleted while starting: release what was attached
                if (job->ok) {
                    job->tunnel.reset();
                    auto client = std::make_shared<cc::Client>(job->client);
                    const auto id = job->started->projection;
                    (void)runAsync([client, id] { (void)client->stopProjection(id); }, [] {});
                }
                return;
            }
            if (job->source) {
                live->p.set_changes_physical_console(job->source->changesPhysicalConsole);
                live->p.set_virtual_desktop_id(job->source->id.value.toBytes());
                live->p.set_source_name(cleanText(job->source->displayName));
            }
            if (!job->ok && reattach) {
                count("projection_reattach_failures");
                log::info(kLog, "projection.reattach_failed",
                          {{"projection", persist::idFromBytes<ProjectionId>(key).toString()},
                           {"code", toString(job->error.code)},
                           {"attempt", static_cast<std::int64_t>(live->reattachAttempt)}});
                const auto code = job->error.code;
                if (job->inactive) {
                    // §14.8 ReadyButInactive: never switch the endpoint's active desktop to recover a frame.
                    count("projection_ready_but_inactive");
                    setProjectionState(*live, v1::PROJECTION_STATE_READY,
                                       "ready_but_inactive: the source was found again after the transport was lost; "
                                       "attaching changes the "
                                       "endpoint's active desktop, publish with confirm=true to do so",
                                       nullptr, true);
                } else if (code == ErrorCode::Unavailable || code == ErrorCode::Timeout ||
                           code == ErrorCode::ResourceExhausted || code == ErrorCode::AlreadyExists) {
                    projectionReattachFailed(*live,
                                             job->error);  // companion / tunnel not back yet: next attempt, or give up
                } else {
                    setProjectionState(*live, job->failState, "automatic re-attach stopped: " + job->error.message,
                                       &job->error);
                    notify(job->failState == v1::PROJECTION_STATE_UNBOUND ? "warning" : "error",
                           "Projection '" + live->p.alias() + "' was not re-attached: " + cleanText(job->error.message),
                           endpointKey);
                }
                return;
            }
            if (!job->ok) {
                count("projection_start_failures");
                log::warn(kLog, "projection.start_failed",
                          {{"projection", persist::idFromBytes<ProjectionId>(key).toString()},
                           {"code", toString(job->error.code)}});
                setProjectionState(*live, job->failState, job->error.message, &job->error);
                notify("error", "Projection '" + live->p.alias() + "' did not start: " + cleanText(job->error.message),
                       endpointKey);
                return;
            }
            if (reattach) {
                count("projection_reattaches");
                setProjectionState(*live, v1::PROJECTION_STATE_STARTING,
                                   "source revalidated; re-attaching through the companion");
            }
            projectionAttach(*live, std::move(*job->started), std::move(job->tunnel));
        });
    if (!st)
        return st;
    if (reattach)
        return {};  // stays STALE (with its attempt counter) until the source is proven again
    setProjectionState(pr, v1::PROJECTION_STATE_STARTING,
                       "revalidating the source and attaching through the companion");
    (*result)["projection"] = persist::idFromBytes<ProjectionId>(pr.key).toString();
    (*result)["status"] = "starting";
    return {};
}

// The companion attached the output and the tunnel is listening: run the ordinary VNC worker
// against 127.0.0.1:<tunnel port>.
void Core::projectionAttach(ProjectionRt& pr, cc::StartedProjection started, std::unique_ptr<cc::Tunnel> tunnel) {
    pr.tunnel = std::move(tunnel);
    pr.remoteStarted = true;
    pr.firstFrame = false;
    pr.p.set_negotiated_mode(protoMode(started.negotiatedMode));
    pr.p.set_changes_physical_console(started.changesPhysicalConsole);
    if (started.size.width != 0 && started.size.height != 0) {
        pr.p.mutable_canonical_size()->set_width(started.size.width);
        pr.p.mutable_canonical_size()->set_height(started.size.height);
    }
    (void)saveProjection(pr);

    v1::ConnectionProfile profile;
    profile.set_id(ConnectionProfileId::generate().value.toBytes());
    profile.set_endpoint_id(pr.p.endpoint_id());
    profile.set_name("projection");
    profile.set_protocol(v1::PROTOCOL_COMPANION_RFB);
    profile.set_host("127.0.0.1");
    profile.set_port(pr.tunnel->localPort());
    // The companion tunnel (mutually pinned TLS 1.3) is the authenticated, encrypted transport;
    // inside it the endpoint-loopback RFB service speaks VncAuth with the one-time password.
    profile.mutable_security()->set_level(v1::SECURITY_LEVEL_ALLOW_UNENCRYPTED);
    profile.mutable_security()->set_allow_legacy_vnc_auth(true);
    profile.set_persistence_policy(v1::PERSISTENCE_POLICY_MANUAL);
    if (pr.p.view_only())
        (*profile.mutable_protocol_options())["view_only"] = "true";

    SessionRt* s = sessionByKey(pr.sessionKey);
    if (!s) {
        s = createSession(pr.p.endpoint_id(), profile);
        s->projectionKey = pr.key;
        pr.sessionKey = s->key;
    } else {
        teardownWorker(*s, false);
        dropSurfaces(*s);
        forceOffline(*s);
        s->profile = profile;
    }
    auto secret = vault::SecureBuffer::copyFromText(started.rfbPassword.view());
    started.rfbPassword.wipe();
    if (!secret) {
        Error e{ErrorCode::Internal, "cannot hold the one-time projection password"};
        releaseProjectionTransport(pr, false);
        setProjectionState(pr, v1::PROJECTION_STATE_ERROR, e.message, &e);
        return;
    }
    s->oneTimeSecret.emplace(std::move(*secret));
    s->userStopped = false;
    s->userRequested = true;
    s->userDisconnected = false;
    s->sched.reset();
    s->reconnectAttempt = 0;
    s->lastError.Clear();
    s->pendingAuth.Clear();
    s->identityPending = false;
    s->hiddenByWorkspace = false;
    applyEvent(*s, SessionEvent::ConnectRequested);
    beginAttempt(*s);
    publishSession(*s);
    publishProjection(pr);
}

// ---------------------------------------------------------------- session hooks

// AuthenticationRequested from a projection's worker: the only credential is the one-time
// password of this attach. No vault, no prompt, never a second time.
void Core::projectionAuth(SessionRt& s, const v1::AuthenticationRequested& req) {
    auto* pr = projectionByKey(s.projectionKey);
    if (s.sm.state() == SessionState::Probing)
        applyEvent(s, SessionEvent::EndpointReachable);
    if (!pr || req.previous_attempt_failed() || !s.oneTimeSecret) {
        s.oneTimeSecret.reset();
        v1::Error err;
        err.set_code(v1::ERROR_CODE_UNAUTHENTICATED);
        err.set_message("the tunnelled RFB service rejected the one-time projection password");
        teardownWorker(s, false);
        dropSurfaces(s);
        projectionSessionDown(s, err);
        return;
    }
    v1::CoreToWorker m;
    auto* pc = m.mutable_provide_credential();
    pc->set_request_id(req.request_id());
    pc->set_kind(req.kind());
    vault::SecureBuffer secret = std::move(*s.oneTimeSecret);
    s.oneTimeSecret.reset();
    if (sendCredentialToWorker(s, m, std::move(secret)))
        count("projection_passwords_delivered");
}

// The transport of a projection failed or dropped (not a user stop).
void Core::projectionSessionDown(SessionRt& s, const v1::Error& err) {
    const bool wasConnected = session::isConnected(s.sm.state());
    if (wasConnected) {
        stopAgent(s);
        audioSessionDown(s);
        if (focused_ == s.key)
            releaseInput(s);
    }
    s.reconnectTimer->stop();
    s.attemptWatchdog->stop();
    s.oneTimeSecret.reset();
    teardownWorker(s, false);
    dropSurfaces(s);
    forceOffline(s);
    s.connectedSinceMs = 0;
    s.lastError = err;
    publishSession(s);
    auto* pr = projectionByKey(s.projectionKey);
    if (!pr)
        return;
    const auto state = pr->p.state();
    if (state != v1::PROJECTION_STATE_STARTING && state != v1::PROJECTION_STATE_LIVE &&
        state != v1::PROJECTION_STATE_SUSPENDED)
        return;
    ++pr->epoch;
    releaseProjectionTransport(*pr, false);
    Error e{static_cast<ErrorCode>(std::max(0, static_cast<int>(err.code()) - 1)), err.message()};
    // §14.8: a lost transport is never simply reconnected. Core runs the full publish sequence
    // again (companion identity, capability, permission, source identity) and never activates
    // anything on the endpoint to recover a frame: see scheduleProjectionReattach().
    if (state == v1::PROJECTION_STATE_STARTING && pr->reattaching) {
        pr->p.set_state(v1::PROJECTION_STATE_STALE);  // still the same round: no second "failed" audit row
        projectionReattachFailed(*pr, Error{ErrorCode::Unavailable, "transport did not come up: " + err.message()});
    } else if (state == v1::PROJECTION_STATE_STARTING) {
        setProjectionState(*pr, v1::PROJECTION_STATE_ERROR, "transport did not come up: " + err.message(), &e);
    } else if (options_.projectionReattachAttempts > 0 && !stopped_) {
        setProjectionState(*pr, v1::PROJECTION_STATE_STALE,
                           "transport lost: " + err.message() + "; revalidating and re-attaching automatically", &e);
        scheduleProjectionReattach(*pr, true);
    } else {
        setProjectionState(*pr, v1::PROJECTION_STATE_STALE,
                           "transport lost: " + err.message() + "; publish again to revalidate and re-attach", &e);
    }
}

// ---------------------------------------------------------------- automatic re-attach of a STALE projection

void Core::scheduleProjectionReattach(ProjectionRt& pr, bool newRound) {
    if (stopped_ || options_.projectionReattachAttempts <= 0 || pr.p.state() != v1::PROJECTION_STATE_STALE)
        return;
    if (newRound)
        pr.reattachAttempt = 0;
    pr.reattaching = true;
    const std::uint64_t seq = ++pr.reattachSeq;
    const int delay = std::min(30000, std::max(1, options_.projectionReattachBaseMs)
                                          << std::min<std::uint32_t>(pr.reattachAttempt, 4));
    const std::string key = pr.key;
    QTimer::singleShot(delay, this, [this, key, seq] { tryProjectionReattach(key, seq); });
    publishProjection(pr);
}

void Core::tryProjectionReattach(const std::string& key, std::uint64_t seq) {
    auto* pr = projectionByKey(key);
    if (!pr || stopped_ || pr->reattachSeq != seq || pr->p.state() != v1::PROJECTION_STATE_STALE)
        return;
    if (shieldActive()) {  // nothing is attached behind the shield; waiting is not an attempt
        const std::uint64_t next = ++pr->reattachSeq;
        QTimer::singleShot(std::max(1000, options_.projectionReattachBaseMs), this,
                           [this, key, next] { tryProjectionReattach(key, next); });
        return;
    }
    ++pr->reattachAttempt;
    count("projection_reattach_attempts");
    ResultMap ignored;
    auto st = startProjection(*pr, false, &ignored, true);
    pr = projectionByKey(key);
    if (!pr || pr->p.state() != v1::PROJECTION_STATE_STALE)
        return;  // startProjection reported a terminal state
    if (!st)
        return projectionReattachFailed(*pr, st.error());
    pr->p.set_state_detail("transport lost; re-attaching automatically (attempt " +
                           std::to_string(pr->reattachAttempt) + " of " +
                           std::to_string(options_.projectionReattachAttempts) + "): revalidating the source");
    publishProjection(*pr);
}

// One attempt failed for a reason that may pass (companion or tunnel not reachable yet).
void Core::projectionReattachFailed(ProjectionRt& pr, const Error& error) {
    const int max = options_.projectionReattachAttempts;
    const std::string attempt = "attempt " + std::to_string(pr.reattachAttempt) + " of " + std::to_string(max);
    if (static_cast<int>(pr.reattachAttempt) < max) {
        setProjectionState(
            pr, v1::PROJECTION_STATE_STALE,
            "transport lost; automatic re-attach " + attempt + " failed (" + error.message + "); retrying", &error);
        scheduleProjectionReattach(pr, false);
        return;
    }
    count("projection_reattach_exhausted");
    ++pr.reattachSeq;
    pr.reattaching = false;
    pr.reattachAttempt = 0;
    setProjectionState(pr, v1::PROJECTION_STATE_STALE,
                       "transport lost; automatic re-attach gave up after " + std::to_string(max) + " attempts (" +
                           error.message + "); publish again to revalidate and re-attach",
                       &error);
    notify("warning",
           "Projection '" + pr.p.alias() + "' could not be re-attached automatically: " + cleanText(error.message),
           pr.p.endpoint_id());
}

// The endpoint (or its companion) answered again: STALE projections whose round already gave up get a new one.
void Core::kickStaleProjections(const std::string& endpointKey) {
    for (auto& [k, pr] : projections_)
        if (pr->p.endpoint_id() == endpointKey && pr->p.state() == v1::PROJECTION_STATE_STALE && !pr->reattaching)
            scheduleProjectionReattach(*pr, true);
}

// stop(): ask every companion that still holds an attached projection of ours to detach it
// (transport only: the output and its applications keep running; the companion rotates the RFB
// password). Bounded: an unreachable companion costs at most Options::shutdownDetachTimeoutMs.
void Core::detachProjectionsAtShutdown() {
    struct Shared {
        std::mutex mutex;
        std::condition_variable cv;
        int remaining = 0, confirmed = 0;
    };
    auto shared = std::make_shared<Shared>();
    int asked = 0;
    for (auto& [k, pr] : projections_) {
        ++pr->epoch;
        ++pr->reattachSeq;
        pr->tunnel.reset();
        if (!pr->remoteStarted || !runner_ || !companions_)
            continue;
        pr->remoteStarted = false;
        const auto comp = companionForEndpoint(pr->p.endpoint_id());
        if (!comp)
            continue;
        auto client =
            std::make_shared<cc::Client>(companionClient(*comp, std::max(200, options_.shutdownDetachTimeoutMs)));
        const auto id = persist::idFromBytes<ProjectionId>(k);
        {
            std::lock_guard lock(shared->mutex);
            ++shared->remaining;
        }
        auto posted = runner_->post([shared, client, id] {
            const auto st = client->stopProjection(id);
            std::lock_guard lock(shared->mutex);
            --shared->remaining;
            if (st || st.error().code == ErrorCode::NotFound)
                ++shared->confirmed;
            shared->cv.notify_all();
        });
        if (!posted) {
            std::lock_guard lock(shared->mutex);
            --shared->remaining;
            continue;
        }
        ++asked;
    }
    if (asked == 0)
        return;
    std::unique_lock lock(shared->mutex);
    shared->cv.wait_for(lock, std::chrono::milliseconds(std::max(200, options_.shutdownDetachTimeoutMs)),
                        [&] { return shared->remaining == 0; });
    count("projection_shutdown_detaches", shared->confirmed);
    log::info(kLog, "projection.detached_at_shutdown", {{"asked", asked}, {"confirmed", shared->confirmed}});
}

// A deliberate close of the transport session (projection.stop, session.disconnect, lock
// policy, end of day).
void Core::projectionSessionClosed(SessionRt& s) {
    s.oneTimeSecret.reset();
    auto* pr = projectionByKey(s.projectionKey);
    if (!pr)
        return;
    const auto state = pr->p.state();
    if (state != v1::PROJECTION_STATE_STARTING && state != v1::PROJECTION_STATE_LIVE &&
        state != v1::PROJECTION_STATE_SUSPENDED && state != v1::PROJECTION_STATE_STALE)
        return;
    ++pr->epoch;
    releaseProjectionTransport(*pr, false);
    setProjectionState(*pr, v1::PROJECTION_STATE_STOPPED,
                       "transport closed; the virtual desktop and its applications keep running");
}

void Core::projectionFrame(SessionRt& s) {
    auto* pr = projectionByKey(s.projectionKey);
    if (!pr || pr->firstFrame)
        return;
    pr->firstFrame = true;
    if (pr->p.state() == v1::PROJECTION_STATE_STARTING)
        setProjectionState(*pr, v1::PROJECTION_STATE_LIVE, "live: first frame received");
}

// Endpoint lock (§14.8): the projected pixels must be shielded and input disabled.
void Core::projectionRemoteLock(SessionRt& s) {
    auto* pr = projectionByKey(s.projectionKey);
    if (!pr)
        return;
    if (s.remoteLocked && pr->p.state() == v1::PROJECTION_STATE_LIVE) {
        if (focused_ == s.key)
            releaseInput(s);
        setProjectionState(*pr, v1::PROJECTION_STATE_SUSPENDED, "endpoint is locked: pixels shielded, input disabled");
    } else if (!s.remoteLocked && pr->p.state() == v1::PROJECTION_STATE_SUSPENDED) {
        setProjectionState(*pr, v1::PROJECTION_STATE_LIVE, "live");
    }
}

void Core::projectionTunnelClosed(const std::string& key, std::uint64_t epoch, const std::string& reason) {
    auto* pr = projectionByKey(key);
    if (!pr || pr->epoch != epoch)
        return;
    count("projection_tunnels_closed");
    log::info(kLog, "projection.tunnel_closed",
              {{"projection", persist::idFromBytes<ProjectionId>(key).toString()}, {"reason", reason}});
    auto* s = sessionByKey(pr->sessionKey);
    if (!s || s->sm.state() == SessionState::Offline)
        return;
    v1::Error err;
    err.set_code(v1::ERROR_CODE_UNAVAILABLE);
    err.set_message("companion tunnel closed (" + reason + ")");
    projectionSessionDown(*s, err);
}

// Closes the tunnel and tells the companion to detach (rotating the RFB password). With
// `destroyOutput` the companion is also asked to destroy the virtual output (voutput.manage).
void Core::releaseProjectionTransport(ProjectionRt& pr, bool destroyOutput) {
    pr.tunnel.reset();
    pr.firstFrame = false;
    if (!pr.remoteStarted && !destroyOutput)
        return;
    pr.remoteStarted = false;
    const auto comp = companionForEndpoint(pr.p.endpoint_id());
    if (!comp || !companions_)
        return;
    auto client = std::make_shared<cc::Client>(companionClient(*comp, options_.relayTimeoutMs));
    const auto id = persist::idFromBytes<ProjectionId>(pr.key);
    auto result = std::make_shared<Status>();
    const std::string key = pr.key;
    (void)runAsync(
        [client, id, destroyOutput, result] {
            cc::StopProjectionOptions o;
            o.destroyVirtualOutput = destroyOutput;
            *result = client->stopProjection(id, o);
        },
        [this, result, key, destroyOutput] {
            if (*result || result->error().code == ErrorCode::NotFound) {
                if (destroyOutput)
                    count("projection_outputs_destroyed");
                return;
            }
            log::warn(kLog, "projection.remote_stop_failed", {{"code", toString(result->error().code)}});
            if (auto* live = projectionByKey(key); live && destroyOutput) {
                Error e = result->error();
                live->p.mutable_last_error()->set_code(protoCode(e.code));
                live->p.mutable_last_error()->set_message("destroying the virtual output failed: " +
                                                          cleanText(e.message));
                publishProjection(*live);
            }
        });
}

void Core::stopProjection(ProjectionRt& pr, bool destroyOutput, const std::string& why) {
    ++pr.epoch;
    const auto before = pr.p.state();
    if (auto* s = sessionByKey(pr.sessionKey); s && s->sm.state() != SessionState::Offline)
        disconnectSession(*s, v1::DISCONNECT_REASON_USER);  // -> projectionSessionClosed
    if (pr.tunnel || pr.remoteStarted || destroyOutput)
        releaseProjectionTransport(pr, destroyOutput);
    if (before == v1::PROJECTION_STATE_STARTING || before == v1::PROJECTION_STATE_LIVE ||
        before == v1::PROJECTION_STATE_SUSPENDED || before == v1::PROJECTION_STATE_STALE || destroyOutput)
        setProjectionState(
            pr, v1::PROJECTION_STATE_STOPPED,
            destroyOutput ? "stopped; the companion was asked to destroy the virtual output"
                          : "transport closed (" + why + "); the virtual desktop and its applications keep running");
}

// The endpoint lost its companion (enrolment removed, association changed).
void Core::companionRemovedFromEndpoint(const std::string& endpointKey) {
    desktopCache_.erase(endpointKey);
    for (auto& [k, pr] : projections_) {
        if (pr->p.endpoint_id() != endpointKey)
            continue;
        ++pr->epoch;
        if (auto* s = sessionByKey(pr->sessionKey); s && s->sm.state() != SessionState::Offline)
            disconnectSession(*s,
                              v1::DISCONNECT_REASON_POLICY);  // releases the transport while the enrolment still exists
        pr->tunnel.reset();
        pr->remoteStarted = false;
        setProjectionState(*pr, v1::PROJECTION_STATE_UNAVAILABLE, "the endpoint's companion is no longer enrolled");
    }
    for (auto& [k, s] : sessions_)
        if (s->endpointKey == endpointKey && s->agentViaCompanion)
            stopAgent(*s);
}

void Core::closeProjectionTunnels() {
    for (auto& [k, pr] : projections_) {
        ++pr->epoch;
        ++pr->reattachSeq;
        pr->tunnel.reset();
    }
}

// ---------------------------------------------------------------- commands

void Core::registerProjectionCommands() {
    registerCommand(
        "projection.publish", "Publish an endpoint virtual desktop as a screen", domain::CommandCategory::Projection,
        {"endpoint", "desktop", "alias", "projection", "width", "height", "view_only", "mode"},
        [this](const Args& a, ResultMap* r) -> Status {
            ProjectionRt* pr = nullptr;
            if (!arg(a, "projection").empty()) {
                pr = projectionByRef(arg(a, "projection"));
                if (!pr)
                    return fail(ErrorCode::NotFound, "no such projection (or the name is ambiguous)");
            } else {
                const auto* e = resolveEndpoint(arg(a, "endpoint"));
                if (!e)
                    return fail(ErrorCode::NotFound, "endpoint not found (or ambiguous / nothing focused)");
                const std::string want = arg(a, "desktop");
                if (want.empty())
                    return fail(ErrorCode::InvalidArgument,
                                "projection.publish needs desktop=<id|name> (see ListVirtualDesktops) or "
                                "projection=<id|alias>");
                auto cit = desktopCache_.find(e->id());
                const pj::VirtualDesktopDescriptor* desc = nullptr;
                int matches = 0;
                if (cit != desktopCache_.end())
                    for (const auto& d : cit->second.descriptors) {
                        const bool hit = d.id.toString() == want || d.providerStableId == want ||
                                         d.companionMarker == want || lowerCopy(d.displayName) == lowerCopy(want);
                        if (!hit)
                            continue;
                        ++matches;
                        desc = &d;
                    }
                if (matches > 1)
                    return fail(ErrorCode::InvalidArgument,
                                "several desktops match '" + want + "'; use the desktop id");
                if (!desc)
                    return fail(ErrorCode::NotFound,
                                "unknown virtual desktop '" + want.substr(0, 64) +
                                    "'; list the endpoint's desktops first (`remotewm endpoint desktops <endpoint>`)");
                // The same source is published once: publishing it again restarts it.
                const auto sel = pj::SourceSelector::fromDescriptor(*desc);
                for (auto& [k, other] : projections_)
                    if (other->p.endpoint_id() == e->id() && other->p.provider_id() == sel.providerStableId &&
                        other->p.companion_marker() == sel.companionMarker)
                        pr = other.get();
                if (!pr) {
                    v1::Projection def;
                    def.set_endpoint_id(e->id());
                    def.set_virtual_desktop_id(desc->id.value.toBytes());
                    def.set_alias(arg(a, "alias"));
                    def.set_view_only(truthy(arg(a, "view_only")));
                    const std::string mode = lowerCopy(arg(a, "mode"));
                    if (mode == "active_only" || mode == "active-only")
                        def.set_requested_mode(v1::DESKTOP_PROJECTION_MODE_ACTIVE_ONLY);
                    else if (mode == "independent")
                        def.set_requested_mode(v1::DESKTOP_PROJECTION_MODE_INDEPENDENT);
                    else if (mode == "dedicated" || mode == "dedicated_virtual_output")
                        def.set_requested_mode(v1::DESKTOP_PROJECTION_MODE_DEDICATED_VIRTUAL_OUTPUT);
                    else if (!mode.empty())
                        return fail(ErrorCode::InvalidArgument, "mode must be active_only, independent or dedicated");
                    def.mutable_canonical_size()->set_width(
                        static_cast<std::uint32_t>(std::atoi(arg(a, "width").c_str())));
                    def.mutable_canonical_size()->set_height(
                        static_cast<std::uint32_t>(std::atoi(arg(a, "height").c_str())));
                    auto created = upsertProjection(def);
                    if (!created)
                        return std::unexpected(created.error());
                    pr = projectionByKey(created->id());
                    if (!pr)
                        return fail(ErrorCode::Internal, "projection vanished");
                } else {
                    pr->p.set_virtual_desktop_id(desc->id.value.toBytes());
                }
            }
            (*r)["alias"] = pr->p.alias();
            (*r)["projection"] = persist::idFromBytes<ProjectionId>(pr->key).toString();
            return startProjection(*pr, truthy(arg(a, "confirm")), r);
        });
    registerCommand(
        "projection.stop", "Stop a projection (closes its transport only)", domain::CommandCategory::Projection,
        {"projection", "destroy"}, [this](const Args& a, ResultMap* r) -> Status {
            auto* pr = projectionByRef(arg(a, "projection"));
            if (!pr)
                return fail(ErrorCode::NotFound, "no such projection (or the name is ambiguous / none focused)");
            const bool destroy = truthy(arg(a, "destroy"));
            // Destroying the output ends the applications on it: a separate, explicit request.
            if (destroy && !truthy(arg(a, "confirm")))
                return fail(ErrorCode::PermissionDenied,
                            "destroy=true ends the applications on the virtual output: pass confirm=true");
            stopProjection(*pr, destroy, "stopped by user");
            (*r)["projection"] = persist::idFromBytes<ProjectionId>(pr->key).toString();
            (*r)["status"] = "stopped";
            (*r)["output"] = destroy ? "destroy_requested" : "kept";
            return {};
        });
    registerCommand("projection.focus", "Focus a projection", domain::CommandCategory::Projection, {"projection"},
                    [this](const Args& a, ResultMap* r) -> Status {
                        auto* pr = projectionByRef(arg(a, "projection"));
                        if (!pr)
                            return fail(ErrorCode::NotFound, "no such projection (or the name is ambiguous)");
                        if (shieldActive())
                            return fail(ErrorCode::Locked, "shield is active");
                        auto* s = sessionByKey(pr->sessionKey);
                        if (!s || !session::isConnected(s->sm.state()))
                            return fail(ErrorCode::Unavailable, "projection is not live (state " +
                                                                    v1::ProjectionState_Name(pr->p.state()) + ")");
                        setFocus(s->key);
                        (*r)["session"] = s->id.toString();
                        (*r)["input_enabled"] = inputEligible(*s) ? "true" : "false";
                        return {};
                    });
}

}  // namespace remotewm::core
