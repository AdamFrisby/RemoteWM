#include "remotewm/projection/types.h"

#include <algorithm>

namespace remotewm::projection {

const char* toString(DesktopProjectionMode m) noexcept {
    switch (m) {
        case DesktopProjectionMode::Unsupported:
            return "Unsupported";
        case DesktopProjectionMode::ActiveOnly:
            return "ActiveOnly";
        case DesktopProjectionMode::Independent:
            return "Independent";
        case DesktopProjectionMode::DedicatedVirtualOutput:
            return "DedicatedVirtualOutput";
    }
    return "Unsupported";
}
const char* toString(PermissionState p) noexcept {
    switch (p) {
        case PermissionState::Granted:
            return "granted";
        case PermissionState::Required:
            return "required";
        case PermissionState::Denied:
            return "denied";
        case PermissionState::Unknown:
            return "unknown";
    }
    return "unknown";
}
const char* toString(IdentityStability s) noexcept {
    switch (s) {
        case IdentityStability::None:
            return "none";
        case IdentityStability::CompanionMarker:
            return "companion_marker";
        case IdentityStability::AcrossReconnect:
            return "across_reconnect";
        case IdentityStability::AcrossReboot:
            return "across_reboot";
    }
    return "none";
}
const char* toString(ProjectionTransportKind k) noexcept {
    switch (k) {
        case ProjectionTransportKind::None:
            return "none";
        case ProjectionTransportKind::RdpNative:
            return "rdp_native";
        case ProjectionTransportKind::Rfb:
            return "rfb";
        case ProjectionTransportKind::CompanionTunnelledRfb:
            return "companion_tunnelled_rfb";
    }
    return "none";
}
const char* toString(CapabilitySource s) noexcept {
    switch (s) {
        case CapabilitySource::ConnectionProfile:
            return "connection_profile";
        case CapabilitySource::NativeAdapter:
            return "native_adapter";
        case CapabilitySource::Companion:
            return "companion";
    }
    return "unknown";
}

bool isValidCanonicalSize(PixelSize s) noexcept {
    return s.width >= 64 && s.height >= 64 && s.width <= kMaxProjectionDimension && s.height <= kMaxProjectionDimension;
}

namespace {
int modeRank(DesktopProjectionMode m) {
    switch (m) {
        case DesktopProjectionMode::Unsupported:
            return 0;
        case DesktopProjectionMode::ActiveOnly:
            return 1;
        case DesktopProjectionMode::DedicatedVirtualOutput:
            return 2;
        case DesktopProjectionMode::Independent:
            return 3;
    }
    return 0;
}
}  // namespace

MergedCapabilities mergeCapabilities(std::vector<SourcedCapabilities> sources) {
    MergedCapabilities m;
    const SourcedCapabilities* best = nullptr;
    for (const auto& s : sources) {
        const int r = modeRank(s.capabilities.bestMode);
        if (r == 0)
            continue;
        if (!best || r > modeRank(best->capabilities.bestMode) ||
            (r == modeRank(best->capabilities.bestMode) && static_cast<int>(s.source) > static_cast<int>(best->source)))
            best = &s;
    }
    if (best) {
        m.effective = best->capabilities;
        m.provenance = best->source;
        m.provenanceName = best->sourceName;
    } else {
        m.effective = ProjectionCapabilities{};
        for (const auto& s : sources) {  // keep the most specific explanation
            if (!s.capabilities.unsupportedReason.empty())
                m.effective.unsupportedReason = s.capabilities.unsupportedReason;
        }
        if (m.effective.unsupportedReason.empty())
            m.effective.unsupportedReason = "No source exposes a projection capability.";
    }
    m.contributions = std::move(sources);
    return m;
}

}  // namespace remotewm::projection
