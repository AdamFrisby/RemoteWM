#include "remotewm/projection/manager.h"

#include <algorithm>

#include "remotewm/base/log.h"

namespace remotewm::projection {

namespace {
bool permissionBlocked(PermissionState p) {
    return p == PermissionState::Required || p == PermissionState::Denied;
}
}  // namespace

ProjectionManager::ProjectionManager(EndpointId endpoint, IVirtualDesktopProvider& provider)
    : endpoint_(endpoint), provider_(provider) {}

DesktopProjection* ProjectionManager::get(ProjectionId id) {
    for (auto& p : projections_)
        if (p.id == id)
            return &p;
    return nullptr;
}
const DesktopProjection* ProjectionManager::find(ProjectionId id) const {
    for (const auto& p : projections_)
        if (p.id == id)
            return &p;
    return nullptr;
}
std::vector<DesktopProjection> ProjectionManager::projections() const {
    return projections_;
}

const VirtualDesktopDescriptor* ProjectionManager::descriptor(VirtualDesktopId id) const {
    for (const auto& d : descriptors_)
        if (d.id == id)
            return &d;
    return nullptr;
}

void ProjectionManager::applyShield(DesktopProjection& p) {
    p.shielded = controllerLocked_ || endpointLocked_;
    p.inputEnabled = acceptsInput(p.state) && !p.shielded && p.inputPolicy == ProjectionInputPolicy::Full;
}

void ProjectionManager::setState(DesktopProjection& p, ProjectionState to, std::string reason) {
    const ProjectionState prev = p.state;
    if (prev != to && !canTransition(prev, to)) {
        log::error("projection", "projection.illegal_transition",
                   {{"projection", p.id.toString()}, {"from", toString(prev)}, {"to", toString(to)}});
        return;  // fail safe: keep the current state
    }
    p.state = to;
    p.stateReason = std::move(reason);
    applyShield(p);
    if (prev != to) {
        log::info("projection", "projection.state_changed",
                  {{"projection", p.id.toString()},
                   {"from", toString(prev)},
                   {"to", toString(to)},
                   {"reason", p.stateReason}});
        if (observer_)
            observer_(p, prev);
    }
}

void ProjectionManager::releaseTransport(DesktopProjection& p, const StopOptions& opts) {
    if (!p.handle)
        return;
    (void)provider_.stopProjection(p.id, opts);
    p.handle.reset();
}

void ProjectionManager::adoptBinding(DesktopProjection& p, const VirtualDesktopDescriptor& d) {
    p.boundSource = d.id;
    p.selector.ordinalHint = d.ordinalHint;  // hints follow the proven source
    p.selector.displayName = d.displayName;
    p.graphicalSession = d.graphicalSession;
    p.changesPhysicalConsole = d.changesPhysicalConsole || d.mode == DesktopProjectionMode::ActiveOnly;
}

Result<std::vector<VirtualDesktopDescriptor>> ProjectionManager::refreshDescriptors() {
    auto r = provider_.enumerate();
    if (!r) {
        descriptors_.clear();
        return r;
    }
    descriptors_ = *r;
    return r;
}

Result<ProjectionId> ProjectionManager::publish(const PublishRequest& req) {
    if (descriptors_.empty()) {
        if (auto r = refreshDescriptors(); !r)
            return std::unexpected(r.error());
    }
    const VirtualDesktopDescriptor* d = descriptor(req.source);
    if (!d)
        return fail(ErrorCode::NotFound, "unknown virtual desktop; enumerate again");
    if (d->mode == DesktopProjectionMode::Unsupported)
        return fail(ErrorCode::Unsupported, "this source does not support projection");
    const DesktopProjectionMode mode =
        req.requestedMode == DesktopProjectionMode::Unsupported ? d->mode : req.requestedMode;
    if (mode != d->mode)
        return fail(ErrorCode::Unsupported, std::string("source only offers ") + toString(d->mode));
    if (!isValidCanonicalSize(req.canonicalSize))
        return fail(ErrorCode::InvalidArgument, "invalid canonical size");
    if (req.alias.empty())
        return fail(ErrorCode::InvalidArgument, "alias required");

    DesktopProjection p;
    p.id = ProjectionId::generate();
    p.alias = req.alias;
    p.endpoint = endpoint_;
    p.provider = d->provider;
    p.selector = SourceSelector::fromDescriptor(*d);
    p.rebindPolicy = req.rebindPolicy;
    p.requestedMode = mode;
    p.canonicalSize = req.canonicalSize;
    p.scale = req.scale;
    p.inputPolicy = req.inputPolicy;
    adoptBinding(p, *d);
    projections_.push_back(std::move(p));
    DesktopProjection& ref = projections_.back();
    if (permissionBlocked(d->permission))
        setState(ref, ProjectionState::PermissionRequired, "provider permission required");
    else
        setState(ref, ProjectionState::Ready, "published");
    return ref.id;
}

Result<ProjectionId> ProjectionManager::restore(DesktopProjection persisted) {
    if (persisted.id.isNil())
        return fail(ErrorCode::InvalidArgument, "projection id required");
    if (get(persisted.id))
        return fail(ErrorCode::AlreadyExists, "projection already registered");
    persisted.endpoint = endpoint_;
    persisted.state = ProjectionState::Unavailable;  // nothing is trusted until revalidated
    persisted.stateReason = "restored; awaiting revalidation";
    persisted.boundSource.reset();
    persisted.handle.reset();
    persisted.negotiatedMode = DesktopProjectionMode::Unsupported;
    projections_.push_back(std::move(persisted));
    applyShield(projections_.back());
    return projections_.back().id;
}

std::optional<ProjectionId> ProjectionManager::liveActiveOnly(const std::string& session) const {
    for (const auto& p : projections_) {
        if (p.requestedMode == DesktopProjectionMode::ActiveOnly && p.graphicalSession == session &&
            (p.state == ProjectionState::Live || p.state == ProjectionState::Starting ||
             p.state == ProjectionState::Suspended))
            return p.id;
    }
    return std::nullopt;
}

Status ProjectionManager::start(ProjectionId id, const StartOptions& opts) {
    DesktopProjection* p = get(id);
    if (!p)
        return fail(ErrorCode::NotFound, "unknown projection");
    switch (p->state) {
        case ProjectionState::Ready:
        case ProjectionState::ReadyButInactive:
        case ProjectionState::Stopped:
        case ProjectionState::Error:
            break;
        case ProjectionState::Live:
        case ProjectionState::Starting:
            return fail(ErrorCode::AlreadyExists, "projection already started");
        case ProjectionState::Unbound:
            return fail(ErrorCode::NotFound, "projection is unbound; rebind explicitly");
        case ProjectionState::PermissionRequired:
            return fail(ErrorCode::PermissionDenied, "provider permission required");
        default:
            return fail(ErrorCode::Unavailable,
                        std::string("projection is ") + toString(p->state) + "; revalidate first");
    }
    const bool activeOnly = p->requestedMode == DesktopProjectionMode::ActiveOnly;
    // VDESK-006: explicit confirmation before anything touches the endpoint console.
    if (activeOnly && !opts.confirmConsoleImpact)
        return fail(ErrorCode::PermissionDenied,
                    "active-only projection switches the endpoint console; explicit confirmation required");

    // Revalidate provider + source identity + permission (§14.8, VDESK-013).
    auto fresh = refreshDescriptors();
    if (!fresh) {
        setState(*p, ProjectionState::Unavailable, "provider enumeration failed");
        return std::unexpected(fresh.error());
    }
    const VirtualDesktopDescriptor* src = nullptr;
    RebindResult rr = resolveSource(p->selector, descriptors_, p->rebindPolicy);
    if (rr.outcome == RebindOutcome::Bound) {
        src = descriptor(rr.descriptor->id);
    } else if (p->boundSource && p->selector.providerStableId.empty() && p->selector.companionMarker.empty()) {
        // No stable identity at all: the binding only holds while the enumeration handle,
        // name and ordinal are all unchanged. Any observable change means Unbound.
        const VirtualDesktopDescriptor* d = descriptor(*p->boundSource);
        if (d && d->displayName == p->selector.displayName && d->ordinalHint == p->selector.ordinalHint)
            src = d;
    }
    if (!src) {
        p->boundSource.reset();
        setState(*p, ProjectionState::Unbound, rr.reason);
        return fail(ErrorCode::NotFound, "source identity cannot be proven: " + rr.reason);
    }
    adoptBinding(*p, *src);
    if (permissionBlocked(src->permission)) {
        setState(*p, ProjectionState::PermissionRequired, "provider permission required");
        return fail(ErrorCode::PermissionDenied, "provider permission required");
    }
    if (src->mode != p->requestedMode) {
        if (p->state != ProjectionState::Error) {
            if (p->state == ProjectionState::Stopped)
                setState(*p, ProjectionState::Ready, "restart");
            setState(*p, ProjectionState::Error, "provider no longer offers the requested mode");
        }
        return fail(ErrorCode::Unsupported, std::string("provider now reports ") + toString(src->mode));
    }

    if (activeOnly) {
        // One live active-only projection per endpoint graphical session.
        if (auto other = liveActiveOnly(p->graphicalSession); other && *other != id) {
            if (!opts.switchExistingActiveOnly)
                return fail(ErrorCode::AlreadyExists,
                            "another active-only projection is live for this endpoint session");
            DesktopProjection* o = get(*other);
            releaseTransport(*o, {});
            setState(*o, ProjectionState::Stopped, "superseded by another active-only projection");
            p = get(id);
        }
    }

    if (p->state == ProjectionState::Stopped || p->state == ProjectionState::Error)
        setState(*p, activeOnly ? ProjectionState::ReadyButInactive : ProjectionState::Ready, "restart");

    if (activeOnly) {
        if (auto a = provider_.activateForActiveOnly(src->id); !a) {
            setState(*p, ProjectionState::Error, "activation failed");
            return a;
        }
    }
    setState(*p, ProjectionState::Starting, "starting");

    ProjectionRequest req;
    req.projection = p->id;
    req.source = src->id;
    req.canonicalSize = p->canonicalSize;
    req.requestedMode = p->requestedMode;
    req.inputPolicy = p->inputPolicy;
    auto h = provider_.startProjection(req);
    if (!h) {
        switch (h.error().code) {
            case ErrorCode::PermissionDenied:
                setState(*p, ProjectionState::PermissionRequired, "permission denied by provider");
                break;
            case ErrorCode::NotFound:
                p->boundSource.reset();
                setState(*p, ProjectionState::Unbound, "source disappeared");
                break;
            default:
                setState(*p, ProjectionState::Error, "provider failed to start projection");
                break;
        }
        return std::unexpected(h.error());
    }
    // Never accept a weaker/different mode than negotiated, nor a non-loopback RFB service.
    const bool rfb = h->transport.kind == ProjectionTransportKind::Rfb ||
                     h->transport.kind == ProjectionTransportKind::CompanionTunnelledRfb;
    if (h->negotiatedMode != p->requestedMode || h->transport.kind == ProjectionTransportKind::None ||
        (rfb && !h->transport.loopbackOnly)) {
        (void)provider_.stopProjection(p->id, {});
        setState(*p, ProjectionState::Error,
                 h->negotiatedMode != p->requestedMode ? "provider negotiated a different mode"
                                                       : "provider offered an unsafe transport");
        return fail(ErrorCode::ProtocolError, p->stateReason);
    }
    p->negotiatedMode = h->negotiatedMode;
    p->handle = std::move(*h);
    return {};
}

void ProjectionManager::onFirstFrame(ProjectionId id) {
    DesktopProjection* p = get(id);
    if (p && p->state == ProjectionState::Starting && p->handle)
        setState(*p, ProjectionState::Live, "fresh frame");
}

Status ProjectionManager::stop(ProjectionId id, const StopOptions& opts) {
    DesktopProjection* p = get(id);
    if (!p)
        return fail(ErrorCode::NotFound, "unknown projection");
    Status result{};
    if (p->handle || opts.destroyVirtualOutput) {
        result = provider_.stopProjection(p->id, opts);
        p->handle.reset();
    }
    if (canTransition(p->state, ProjectionState::Stopped))
        setState(*p, ProjectionState::Stopped, "stopped by user");
    return result;
}

Status ProjectionManager::remove(ProjectionId id) {
    DesktopProjection* p = get(id);
    if (!p)
        return fail(ErrorCode::NotFound, "unknown projection");
    releaseTransport(*p, {});  // transport only; the endpoint desktop is never deleted
    std::erase_if(projections_, [id](const DesktopProjection& x) { return x.id == id; });
    return {};
}

Result<RebindResult> ProjectionManager::rebind(ProjectionId id) {
    DesktopProjection* p = get(id);
    if (!p)
        return fail(ErrorCode::NotFound, "unknown projection");
    auto fresh = refreshDescriptors();
    if (!fresh) {
        p->handle.reset();
        if (p->state == ProjectionState::Live || p->state == ProjectionState::Suspended)
            setState(*p, ProjectionState::Stale, "provider unreachable");
        else if (p->state == ProjectionState::Starting)
            setState(*p, ProjectionState::Error, "provider unreachable");
        else if (canTransition(p->state, ProjectionState::Unavailable))
            setState(*p, ProjectionState::Unavailable, "provider unreachable");
        return std::unexpected(fresh.error());
    }
    RebindResult rr = resolveSource(p->selector, descriptors_, p->rebindPolicy);
    if (rr.outcome != RebindOutcome::Bound) {
        releaseTransport(*p, {});
        p->boundSource.reset();
        setState(*p, ProjectionState::Unbound, rr.reason);
        return rr;
    }
    const VirtualDesktopDescriptor& d = *rr.descriptor;
    adoptBinding(*p, d);
    if (permissionBlocked(d.permission)) {
        releaseTransport(*p, {});
        setState(*p, ProjectionState::PermissionRequired, "provider permission required");
        return rr;
    }
    const bool running = p->state == ProjectionState::Live || p->state == ProjectionState::Starting ||
                         p->state == ProjectionState::Suspended;
    if (running) {
        if (p->handle && p->handle->source != d.id) {
            // The enumeration handle changed underneath a running transport: it can no longer
            // be trusted to show the proven source.
            releaseTransport(*p, {});
            setState(*p, ProjectionState::Stale, "source handle changed; restart required");
        }
        return rr;
    }
    if (p->state == ProjectionState::Ready || p->state == ProjectionState::ReadyButInactive)
        return rr;
    // Never auto-activate, never auto-start (§14.8).
    if (p->requestedMode == DesktopProjectionMode::ActiveOnly)
        setState(*p, ProjectionState::ReadyButInactive, "revalidated; awaiting explicit activation");
    else
        setState(*p, ProjectionState::Ready, "revalidated");
    return rr;
}

Status ProjectionManager::confirmRebind(ProjectionId id, VirtualDesktopId chosen) {
    DesktopProjection* p = get(id);
    if (!p)
        return fail(ErrorCode::NotFound, "unknown projection");
    if (p->state == ProjectionState::Live || p->state == ProjectionState::Starting ||
        p->state == ProjectionState::Suspended)
        return fail(ErrorCode::InvalidArgument, "stop the projection before rebinding it");
    const VirtualDesktopDescriptor* d = descriptor(chosen);
    if (!d)
        return fail(ErrorCode::NotFound, "unknown virtual desktop; enumerate again");
    if (d->mode == DesktopProjectionMode::Unsupported)
        return fail(ErrorCode::Unsupported, "source does not support projection");
    if (d->mode != p->requestedMode)
        return fail(ErrorCode::Unsupported, std::string("source only offers ") + toString(d->mode));
    p->provider = d->provider;
    p->selector = SourceSelector::fromDescriptor(*d);
    adoptBinding(*p, *d);
    if (permissionBlocked(d->permission))
        setState(*p, ProjectionState::PermissionRequired, "provider permission required");
    else if (p->requestedMode == DesktopProjectionMode::ActiveOnly)
        setState(*p, ProjectionState::ReadyButInactive, "rebound by user; awaiting explicit activation");
    else
        setState(*p, ProjectionState::Ready, "rebound by user");
    return {};
}

void ProjectionManager::onTransportLost(ProjectionId id) {
    DesktopProjection* p = get(id);
    if (!p)
        return;
    p->handle.reset();
    if (p->state == ProjectionState::Live || p->state == ProjectionState::Suspended)
        setState(*p, ProjectionState::Stale, "transport lost");
    else if (p->state == ProjectionState::Starting)
        setState(*p, ProjectionState::Error, "transport lost while starting");
}

Status ProjectionManager::onReconnected(ProjectionId id) {
    auto r = rebind(id);
    if (!r)
        return std::unexpected(r.error());
    return {};
}

void ProjectionManager::onProviderLost() {
    descriptors_.clear();
    for (auto& p : projections_) {
        p.handle.reset();
        p.boundSource.reset();
        switch (p.state) {
            case ProjectionState::Live:
            case ProjectionState::Suspended:
                setState(p, ProjectionState::Stale, "provider lost");
                break;
            case ProjectionState::Unbound:
            case ProjectionState::Stopped:
            case ProjectionState::Unavailable:
                break;
            default:
                setState(p, ProjectionState::Unavailable, "provider lost");
                break;
        }
    }
}

void ProjectionManager::onPermissionRevoked() {
    for (auto& p : projections_) {
        if (!canTransition(p.state, ProjectionState::PermissionRequired))
            continue;
        if (p.state == ProjectionState::Unavailable || p.state == ProjectionState::Unbound ||
            p.state == ProjectionState::Stopped)
            continue;
        releaseTransport(p, {});
        setState(p, ProjectionState::PermissionRequired, "permission revoked");
    }
}

void ProjectionManager::setControllerLocked(bool locked) {
    controllerLocked_ = locked;
    for (auto& p : projections_)
        applyShield(p);
}

void ProjectionManager::setEndpointLocked(bool locked) {
    endpointLocked_ = locked;
    for (auto& p : projections_) {
        if (locked && p.state == ProjectionState::Live)
            setState(p, ProjectionState::Suspended, "endpoint locked");
        else if (!locked && p.state == ProjectionState::Suspended && p.handle)
            setState(p, ProjectionState::Live, "endpoint unlocked");
        applyShield(p);
    }
}

}  // namespace remotewm::projection
