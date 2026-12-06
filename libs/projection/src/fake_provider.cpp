#include "remotewm/projection/fake_provider.h"

#include <algorithm>

namespace remotewm::projection {

FakeProvider::FakeProvider(EndpointId endpoint) : endpoint_(endpoint) {
    caps_.bestMode = DesktopProjectionMode::Independent;
    caps_.canEnumerate = true;
    caps_.identityQuality = IdentityStability::AcrossReboot;
    caps_.simultaneousProjectionLimit = 8;
    caps_.inputIsolation = true;
    caps_.capturePermission = caps_.controlPermission = PermissionState::Granted;
    caps_.survivesReorder = caps_.survivesReconnect = true;
    caps_.transport = ProjectionTransportKind::CompanionTunnelledRfb;
}

VirtualDesktopDescriptor& FakeProvider::addDesktop(std::string name, DesktopProjectionMode mode, std::string stableId,
                                                   std::string marker) {
    VirtualDesktopDescriptor d;
    d.id = VirtualDesktopId::generate();
    d.endpoint = endpoint_;
    d.providerStableId = std::move(stableId);
    d.companionMarker = std::move(marker);
    d.displayName = std::move(name);
    d.provider = "fake";
    d.providerType = ProviderType::Other;
    d.ordinalHint = static_cast<std::int32_t>(desktops_.size());
    d.mode = mode;
    d.active = desktops_.empty();
    d.changesPhysicalConsole = mode == DesktopProjectionMode::ActiveOnly;
    d.supportsMultipleProjections = mode == DesktopProjectionMode::Independent;
    d.permission = PermissionState::Granted;
    d.identityStability = !d.providerStableId.empty()  ? IdentityStability::AcrossReboot
                          : !d.companionMarker.empty() ? IdentityStability::CompanionMarker
                                                       : IdentityStability::None;
    d.stableAcrossReboot = !d.providerStableId.empty();
    d.graphicalSession = "seat0";
    desktops_.push_back(std::move(d));
    return desktops_.back();
}

void FakeProvider::removeDesktop(const std::string& name) {
    std::erase_if(desktops_, [&](const auto& d) { return d.displayName == name; });
    for (std::size_t i = 0; i < desktops_.size(); ++i)
        desktops_[i].ordinalHint = static_cast<std::int32_t>(i);
}

void FakeProvider::reorder(const std::vector<std::string>& names) {
    std::vector<VirtualDesktopDescriptor> out;
    for (const auto& n : names)
        for (auto& d : desktops_)
            if (d.displayName == n)
                out.push_back(d);
    desktops_ = std::move(out);
    for (std::size_t i = 0; i < desktops_.size(); ++i)
        desktops_[i].ordinalHint = static_cast<std::int32_t>(i);
}

void FakeProvider::simulateRestart() {
    for (auto& d : desktops_) {
        d.id = VirtualDesktopId::generate();
        if (!d.stableAcrossReboot && !d.providerStableId.empty())
            d.providerStableId = "volatile-" + d.id.toString();
    }
    liveProjections.clear();
}

void FakeProvider::setActive(const std::string& name) {
    for (auto& d : desktops_)
        d.active = d.displayName == name;
}
std::optional<std::string> FakeProvider::activeDesktopName() const {
    for (const auto& d : desktops_)
        if (d.active.value_or(false))
            return d.displayName;
    return std::nullopt;
}
VirtualDesktopDescriptor* FakeProvider::desktop(const std::string& name) {
    for (auto& d : desktops_)
        if (d.displayName == name)
            return &d;
    return nullptr;
}

namespace {
template <typename R>
std::optional<R> takeFailure(std::optional<Error>& slot) {
    if (!slot)
        return std::nullopt;
    Error e = std::move(*slot);
    slot.reset();
    return R(std::unexpected<Error>(std::move(e)));
}
}  // namespace

Result<std::vector<VirtualDesktopDescriptor>> FakeProvider::enumerate() {
    ++calls.enumerate;
    if (auto f = takeFailure<Result<std::vector<VirtualDesktopDescriptor>>>(failEnumerate))
        return *f;
    return desktops_;
}

Result<ProjectionHandle> FakeProvider::startProjection(const ProjectionRequest& req) {
    ++calls.start;
    if (auto f = takeFailure<Result<ProjectionHandle>>(failStart))
        return *f;
    auto it = std::find_if(desktops_.begin(), desktops_.end(), [&](const auto& d) { return d.id == req.source; });
    if (it == desktops_.end())
        return fail(ErrorCode::NotFound, "source desktop not found");
    if (it->mode == DesktopProjectionMode::Unsupported)
        return fail(ErrorCode::Unsupported, "projection unsupported");
    if (it->mode != req.requestedMode)
        return fail(ErrorCode::Unsupported, "requested mode not offered for this source");
    if (it->permission != PermissionState::Granted)
        return fail(ErrorCode::PermissionDenied, "permission required");
    if (it->mode == DesktopProjectionMode::ActiveOnly && !it->active.value_or(false))
        return fail(ErrorCode::InvalidArgument, "active-only source is not the active desktop");
    if (caps_.simultaneousProjectionLimit && liveProjections.size() >= caps_.simultaneousProjectionLimit)
        return fail(ErrorCode::ResourceExhausted, "simultaneous projection limit reached");
    liveProjections.push_back(req.projection);
    log.push_back("start:" + it->displayName);
    ProjectionHandle h;
    h.projection = req.projection;
    h.source = req.source;
    h.negotiatedMode = it->mode;
    h.actualSize = req.canonicalSize;
    h.transport.kind = ProjectionTransportKind::CompanionTunnelledRfb;
    h.transport.host = "127.0.0.1";
    h.transport.port = nextPort_++;
    h.transport.loopbackOnly = true;
    h.transport.requiresAuthenticatedTunnel = true;
    return h;
}

Status FakeProvider::stopProjection(ProjectionId id, const StopOptions& opts) {
    ++calls.stop;
    if (auto f = takeFailure<Status>(failStop))
        return *f;
    std::erase(liveProjections, id);
    if (opts.destroyVirtualOutput)
        ++calls.destroyed;
    log.push_back(opts.destroyVirtualOutput ? "stop+destroy" : "stop");
    return {};
}

Status FakeProvider::activateForActiveOnly(VirtualDesktopId id) {
    ++calls.activate;
    if (auto f = takeFailure<Status>(failActivate))
        return *f;
    auto it = std::find_if(desktops_.begin(), desktops_.end(), [&](const auto& d) { return d.id == id; });
    if (it == desktops_.end())
        return fail(ErrorCode::NotFound, "desktop not found");
    for (auto& d : desktops_)
        d.active = d.id == id;
    activations.push_back(id);
    log.push_back("activate:" + it->displayName);
    return {};
}

}  // namespace remotewm::projection
