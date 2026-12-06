// Companion-side host for IVirtualDesktopProvider (design §5.15, §8.13, §31.3, VDESK-008/010).
#include <algorithm>

#include "relay.h"
#include "remotewm/base/log.h"
#include "remotewm/projection/platform_stubs.h"
#include "remotewm/projection/xvnc_provider.h"

namespace remotewm::companion {
namespace pj = remotewm::projection;

namespace {
constexpr std::size_t kMaxEntries = 64;
constexpr std::size_t kMaxEvents = 256;
}  // namespace

std::shared_ptr<pj::IVirtualDesktopProvider> makePlatformProjectionProvider(const RelayConfig& config,
                                                                            std::string& nameOut) {
#if defined(_WIN32)
    (void)config;
    nameOut = "windows-virtual-desktop";
    return pj::makeWindowsProvider();
#elif defined(__APPLE__)
    (void)config;
    nameOut = "macos-space";
    return pj::makeMacOsProvider();
#else
    if (config.projectionOutputs.empty()) {
        nameOut = "none";
        return std::make_shared<pj::UnsupportedPlatformProvider>(
            pj::ProviderType::CompanionVirtualOutput,
            "no dedicated virtual output is configured on this companion (config: projection.outputs)");
    }
    pj::XvncProviderConfig cfg;
    cfg.endpoint = EndpointId::generate();
    cfg.xvncPath = config.xvncPath;
    cfg.vncpasswdPath = config.vncpasswdPath;
    cfg.vncconfigPath = config.vncconfigPath;
    cfg.runtimeDir = config.projectionRuntimeDir;
    for (const auto& o : config.projectionOutputs)
        cfg.outputs.push_back({o.name, o.sessionCommand});
    cfg.maxOutputs = static_cast<std::uint32_t>(cfg.outputs.size());
    nameOut = "xvnc-virtual-output";
    return std::make_shared<pj::XvncVirtualOutputProvider>(std::move(cfg));
#endif
}

ProjectionService::ProjectionService(std::shared_ptr<pj::IVirtualDesktopProvider> provider, std::string providerName,
                                     NowFn now)
    : provider_(std::move(provider)), providerName_(std::move(providerName)), now_(std::move(now)) {}

pj::ProjectionCapabilities ProjectionService::capabilities() const {
    std::lock_guard lock(mutex_);
    return provider_->capabilities();
}

Result<std::vector<pj::VirtualDesktopDescriptor>> ProjectionService::enumerate() {
    std::lock_guard lock(mutex_);
    return provider_->enumerate();
}

ProjectionService::Entry* ProjectionService::find(const std::string& owner, ProjectionId id) {
    for (auto& e : entries_)
        if (e.info.id == id && e.owner == owner)
            return &e;
    return nullptr;
}

void ProjectionService::emit(const Entry& e, EventKind kind, std::string reason) {
    Event ev;
    ev.seq = ++seq_;
    ev.unixMs = now_();
    ev.projection = e.info.id;
    ev.kind = kind;
    ev.reason = std::move(reason);
    events_.push_back({e.owner, std::move(ev)});
    while (events_.size() > kMaxEvents)
        events_.pop_front();
}

void ProjectionService::detach(Entry& e, Lifecycle state, EventKind kind, const std::string& reason, bool destroy,
                               Status* providerResult) {
    Status r = provider_->stopProjection(e.info.id, pj::StopOptions{.destroyVirtualOutput = destroy});
    if (e.live)
        e.live->store(false);  // every tunnel of this projection closes
    e.port = 0;
    e.info.state = state;
    e.info.reason = reason;
    emit(e, kind, reason);
    if (providerResult)
        *providerResult = std::move(r);
}

Result<ProjectionService::Started> ProjectionService::start(const std::string& owner, const StartArgs& args) {
    std::lock_guard lock(mutex_);
    if (!pj::isValidCanonicalSize(args.canonicalSize))
        return fail(ErrorCode::InvalidArgument, "invalid canonical size");
    auto descriptors = provider_->enumerate();
    if (!descriptors)
        return std::unexpected(descriptors.error());
    const auto d = std::ranges::find_if(*descriptors, [&](const auto& x) { return x.id == args.source; });
    if (d == descriptors->end())
        return fail(ErrorCode::NotFound, "unknown desktop source; enumerate again");
    if (d->permission == pj::PermissionState::Required || d->permission == pj::PermissionState::Denied)
        return fail(ErrorCode::PermissionDenied, "the endpoint provider needs a permission the user has not granted");
    if (d->mode == pj::DesktopProjectionMode::Unsupported)
        return fail(ErrorCode::Unsupported, "source cannot be projected");
    const auto mode = args.requestedMode == pj::DesktopProjectionMode::Unsupported ? d->mode : args.requestedMode;
    // Never silently substitute a weaker or different mode (VDESK-002/006).
    if (mode != d->mode)
        return fail(ErrorCode::Unsupported, std::string("source offers ") + pj::toString(d->mode) + " only");
    const bool consoleImpact = mode == pj::DesktopProjectionMode::ActiveOnly || d->changesPhysicalConsole;
    if (consoleImpact && !args.confirmConsoleImpact)
        return fail(ErrorCode::PermissionDenied,
                    std::string(kConfirmationRequired) + ": this projection changes the endpoint's physical console");

    const ProjectionId id = args.id.isNil() ? ProjectionId::generate() : args.id;
    Entry* existing = nullptr;
    for (auto& e : entries_)
        if (e.info.id == id)
            existing = &e;
    if (existing && existing->owner != owner)
        return fail(ErrorCode::AlreadyExists, "projection id is in use");
    if (!existing && entries_.size() >= kMaxEntries) {
        const auto dead =
            std::ranges::find_if(entries_, [](const Entry& e) { return e.info.state != Lifecycle::Live; });
        if (dead == entries_.end())
            return fail(ErrorCode::ResourceExhausted, "too many projections");
        entries_.erase(dead);
    }

    if (mode == pj::DesktopProjectionMode::ActiveOnly)
        if (auto a = provider_->activateForActiveOnly(d->id); !a)
            return std::unexpected(a.error());
    pj::ProjectionRequest req;
    req.projection = id;
    req.source = d->id;
    req.canonicalSize = args.canonicalSize;
    req.requestedMode = mode;
    req.inputPolicy = args.viewOnly ? pj::ProjectionInputPolicy::ViewOnly : pj::ProjectionInputPolicy::Full;
    auto handle = provider_->startProjection(req);
    if (!handle)
        return std::unexpected(handle.error());
    // The companion only ever tunnels to a loopback-only RFB service it started itself (§20.2).
    const auto& t = handle->transport;
    const bool rfb =
        t.kind == pj::ProjectionTransportKind::Rfb || t.kind == pj::ProjectionTransportKind::CompanionTunnelledRfb;
    if (handle->negotiatedMode != mode || !rfb || !t.loopbackOnly || t.host != "127.0.0.1" || t.port == 0) {
        (void)provider_->stopProjection(id, {});
        return fail(ErrorCode::Internal,
                    "provider offered a different mode or a transport that is not loopback-only RFB");
    }

    existing = nullptr;  // entries_ may have been compacted above: look again
    for (auto& e : entries_)
        if (e.info.id == id)
            existing = &e;
    if (!existing) {
        entries_.emplace_back();
        existing = &entries_.back();
        existing->owner = owner;
        existing->info.id = id;
    }
    if (existing->live)
        existing->live->store(false);  // re-attach rotated the password: old tunnels go
    existing->live = std::make_shared<std::atomic<bool>>(true);
    existing->port = t.port;
    existing->info.source = d->id;
    existing->info.state = Lifecycle::Live;
    existing->info.reason = "started";
    existing->info.mode = handle->negotiatedMode;
    existing->info.size = handle->actualSize;
    emit(*existing, EventKind::Started, "started");

    Started out;
    out.id = id;
    out.negotiatedMode = handle->negotiatedMode;
    out.actualSize = handle->actualSize;
    out.oneTimePassword = std::move(handle->transport.oneTimePassword);
    out.changesPhysicalConsole = consoleImpact;
    return out;
}

Status ProjectionService::stop(const std::string& owner, ProjectionId id, bool destroy) {
    std::lock_guard lock(mutex_);
    Entry* e = find(owner, id);
    if (!e)
        return fail(ErrorCode::NotFound, "unknown projection");
    if (e->info.state == Lifecycle::Destroyed)
        return {};
    if (e->info.state != Lifecycle::Live && !destroy)
        return {};  // transport is already closed
    Status result{};
    if (destroy)
        detach(*e, Lifecycle::Destroyed, EventKind::Destroyed, "virtual output destroyed on request", true, &result);
    else
        detach(*e, Lifecycle::Stopped, EventKind::Stopped, "stopped by controller", false, &result);
    return result;
}

Result<ProjectionService::TunnelGrant> ProjectionService::openTunnel(const std::string& owner, ProjectionId id) {
    std::lock_guard lock(mutex_);
    Entry* e = find(owner, id);
    if (!e)
        return fail(ErrorCode::NotFound, "unknown projection");
    if (e->info.state != Lifecycle::Live || e->port == 0 || !e->live || !e->live->load())
        return fail(ErrorCode::Unavailable, "projection is not live");
    ++e->info.openTunnels;
    emit(*e, EventKind::TunnelOpened, "tunnel opened");
    return TunnelGrant{e->port, e->live};
}

void ProjectionService::tunnelClosed(ProjectionId id, bool targetFailed) {
    std::lock_guard lock(mutex_);
    for (auto& e : entries_) {
        if (e.info.id != id)
            continue;
        if (e.info.openTunnels > 0)
            --e.info.openTunnels;
        emit(e, EventKind::TunnelClosed, "tunnel closed");
        if (targetFailed && e.info.state == Lifecycle::Live) {
            // The loopback RFB service is gone (output died). Fail safe: no silent substitute.
            if (e.live)
                e.live->store(false);
            (void)provider_->stopProjection(e.info.id, {});
            e.port = 0;
            e.info.state = Lifecycle::Error;
            e.info.reason = "projection transport is not reachable";
            emit(e, EventKind::TransportFailed, e.info.reason);
        }
        return;
    }
}

void ProjectionService::revokeOwner(const std::string& owner) {
    std::lock_guard lock(mutex_);
    for (auto& e : entries_)
        if (e.owner == owner && e.info.state == Lifecycle::Live)
            detach(e, Lifecycle::PermissionRequired, EventKind::PermissionRevoked, "projection scope revoked", false,
                   nullptr);
}

ProjectionService::Snapshot ProjectionService::status(const std::string& owner, std::uint64_t afterSeq) const {
    std::lock_guard lock(mutex_);
    Snapshot s;
    for (const auto& e : entries_)
        if (e.owner == owner)
            s.projections.push_back(e.info);
    for (const auto& oe : events_)
        if (oe.owner == owner && oe.event.seq > afterSeq)
            s.events.push_back(oe.event);
    s.lastSeq = seq_;
    return s;
}

}  // namespace remotewm::companion
