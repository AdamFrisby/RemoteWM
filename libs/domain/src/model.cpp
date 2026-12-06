#include "remotewm/domain/model.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <utility>

namespace remotewm::domain {
namespace {

std::string normalise(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '_' || c == '-' || c == ' ')
            continue;
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

template <typename E, std::size_t N>
std::string_view nameOf(const std::array<std::pair<E, std::string_view>, N>& table, E v) noexcept {
    for (const auto& [e, n] : table)
        if (e == v)
            return n;
    return "unknown";
}

template <typename E, std::size_t N>
bool parseOf(const std::array<std::pair<E, std::string_view>, N>& table, std::string_view s, E& out) noexcept {
    const std::string want = normalise(s);
    if (want.empty())
        return false;
    for (const auto& [e, n] : table) {
        if (normalise(n) == want) {
            out = e;
            return true;
        }
    }
    return false;
}

template <typename E, std::size_t N>
using Table = std::array<std::pair<E, std::string_view>, N>;

#define REMOTEWM_ENUM_IMPL(E, tbl)                         \
    std::string_view toString(E v) noexcept {              \
        return nameOf(tbl, v);                             \
    }                                                      \
    bool fromString(std::string_view s, E& out) noexcept { \
        return parseOf(tbl, s, out);                       \
    }

constexpr Table<OsFamily, 4> kOs{{{OsFamily::Unknown, "unknown"},
                                  {OsFamily::Windows, "windows"},
                                  {OsFamily::Linux, "linux"},
                                  {OsFamily::MacOs, "macos"}}};
// "rfb" is an accepted alias on parse.
constexpr Table<Protocol, 4> kProto{
    {{Protocol::Unknown, "unknown"}, {Protocol::Rdp, "rdp"}, {Protocol::Vnc, "vnc"}, {Protocol::Vnc, "rfb"}}};
constexpr Table<SessionMode, 4> kMode{{{SessionMode::Session, "session"},
                                       {SessionMode::ConsoleMirror, "console_mirror"},
                                       {SessionMode::CurrentSessionShare, "current_session_share"},
                                       {SessionMode::Unknown, "unknown"}}};
constexpr Table<VisibilityTier, 6> kTier{{{VisibilityTier::Focused, "focused"},
                                          {VisibilityTier::Visible, "visible"},
                                          {VisibilityTier::Thumbnail, "thumbnail"},
                                          {VisibilityTier::HiddenPersistent, "hidden_persistent"},
                                          {VisibilityTier::Shielded, "shielded"},
                                          {VisibilityTier::Disconnected, "disconnected"}}};
constexpr Table<DisplayPolicy, 4> kDisplay{{{DisplayPolicy::StableCanvas, "stable_canvas"},
                                            {DisplayPolicy::AdaptiveFocus, "adaptive_focus"},
                                            {DisplayPolicy::WorkspaceBound, "workspace_bound"},
                                            {DisplayPolicy::ExplicitMultiMonitor, "explicit_multi_monitor"}}};
constexpr Table<FitMode, 5> kFit{{{FitMode::Contain, "contain"},
                                  {FitMode::Cover, "cover"},
                                  {FitMode::OneToOne, "one_to_one"},
                                  {FitMode::Stretch, "stretch"},
                                  {FitMode::SmartPan, "smart_pan"}}};
constexpr Table<PersistencePolicy, 7> kPersist{
    {{PersistencePolicy::Manual, "manual"},
     {PersistencePolicy::WhileVisible, "while_visible"},
     {PersistencePolicy::WhileWorkspaceActive, "while_workspace_active"},
     {PersistencePolicy::MaintainWhileControllerLoggedIn, "maintain_while_controller_logged_in"},
     {PersistencePolicy::AlwaysConnectedWhileAppRuns, "always_connected_while_app_runs"},
     {PersistencePolicy::SensitiveDisconnectOnLock, "sensitive_disconnect_on_lock"},
     {PersistencePolicy::NeverAutoConnect, "never_auto_connect"}}};
constexpr Table<ControllerLockPolicy, 3> kLock{{{ControllerLockPolicy::ShieldedPersistence, "shielded_persistence"},
                                                {ControllerLockPolicy::DisconnectSensitive, "disconnect_sensitive"},
                                                {ControllerLockPolicy::DisconnectAll, "disconnect_all"}}};
constexpr Table<FingerprintPolicy, 5> kFp{{{FingerprintPolicy::Pin, "pin"},
                                           {FingerprintPolicy::TrustOnFirstUse, "trust_on_first_use"},
                                           {FingerprintPolicy::TrustOnFirstUse, "tofu"},
                                           {FingerprintPolicy::CaValidated, "ca_validated"},
                                           {FingerprintPolicy::PromptAlways, "prompt_always"}}};
constexpr Table<AddressScope, 4> kScope{{{AddressScope::Unknown, "unknown"},
                                         {AddressScope::Lan, "lan"},
                                         {AddressScope::Overlay, "overlay"},
                                         {AddressScope::Public, "public"}}};
constexpr Table<AuthType, 5> kAuth{{{AuthType::None, "none"},
                                    {AuthType::Password, "password"},
                                    {AuthType::Nla, "nla"},
                                    {AuthType::VncPassword, "vnc_password"},
                                    {AuthType::Certificate, "certificate"}}};
constexpr Table<ReauthPolicy, 3> kReauth{
    {{ReauthPolicy::Never, "never"}, {ReauthPolicy::Biometric, "biometric"}, {ReauthPolicy::Passphrase, "passphrase"}}};
constexpr Table<PolicyRule, 3> kRule{
    {{PolicyRule::Allow, "allow"}, {PolicyRule::Prompt, "prompt"}, {PolicyRule::Deny, "deny"}}};
constexpr Table<AudioPlaybackPolicy, 4> kAudio{{{AudioPlaybackPolicy::Off, "off"},
                                                {AudioPlaybackPolicy::FollowFocus, "follow_focus"},
                                                {AudioPlaybackPolicy::Pinned, "pinned"},
                                                {AudioPlaybackPolicy::Always, "always"}}};
constexpr Table<Orientation, 2> kOrient{{{Orientation::Landscape, "landscape"}, {Orientation::Portrait, "portrait"}}};
constexpr Table<DesktopProjectionMode, 4> kProjMode{
    {{DesktopProjectionMode::Unsupported, "unsupported"},
     {DesktopProjectionMode::ActiveOnly, "active_only"},
     {DesktopProjectionMode::Independent, "independent"},
     {DesktopProjectionMode::DedicatedVirtualOutput, "dedicated_virtual_output"}}};
constexpr Table<DesktopProviderType, 6> kProvider{
    {{DesktopProviderType::Other, "other"},
     {DesktopProviderType::WindowsVirtualDesktop, "windows_virtual_desktop"},
     {DesktopProviderType::LinuxWorkspace, "linux_workspace"},
     {DesktopProviderType::MacosSpace, "macos_space"},
     {DesktopProviderType::CompanionVirtualOutput, "companion_virtual_output"},
     {DesktopProviderType::EndpointCompanion, "endpoint_companion"}}};
constexpr Table<PermissionState, 6> kPerm{{{PermissionState::Unknown, "unknown"},
                                           {PermissionState::NotRequired, "not_required"},
                                           {PermissionState::Required, "required"},
                                           {PermissionState::Granted, "granted"},
                                           {PermissionState::Denied, "denied"},
                                           {PermissionState::Revoked, "revoked"}}};
constexpr Table<IdentityStability, 4> kStab{{{IdentityStability::None, "none"},
                                             {IdentityStability::ProviderSession, "provider-session"},
                                             {IdentityStability::AcrossReconnect, "across-reconnect"},
                                             {IdentityStability::AcrossReboot, "across-reboot"}}};
constexpr Table<ProjectionState, 11> kProjState{{{ProjectionState::Unavailable, "unavailable"},
                                                 {ProjectionState::PermissionRequired, "permission_required"},
                                                 {ProjectionState::Ready, "ready"},
                                                 {ProjectionState::ReadyButInactive, "ready_but_inactive"},
                                                 {ProjectionState::Starting, "starting"},
                                                 {ProjectionState::Live, "live"},
                                                 {ProjectionState::Suspended, "suspended"},
                                                 {ProjectionState::Stale, "stale"},
                                                 {ProjectionState::Error, "error"},
                                                 {ProjectionState::Unbound, "unbound"},
                                                 {ProjectionState::Stopped, "stopped"}}};
constexpr Table<ProjectionRoute, 3> kRoute{
    {{ProjectionRoute::RdpNative, "rdp_native"},
     {ProjectionRoute::Rfb, "rfb"},
     {ProjectionRoute::AuthenticatedCompanionTunnel, "authenticated_companion_tunnel"}}};
constexpr Table<AmbiguousSourcePolicy, 2> kAmbig{
    {{AmbiguousSourcePolicy::Unbound, "unbound"}, {AmbiguousSourcePolicy::Prompt, "prompt"}}};
constexpr Table<EndpointStatus, 13> kStatus{{{EndpointStatus::Offline, "offline"},
                                             {EndpointStatus::Sleeping, "sleeping"},
                                             {EndpointStatus::Waking, "waking"},
                                             {EndpointStatus::Probing, "probing"},
                                             {EndpointStatus::Authenticating, "authenticating"},
                                             {EndpointStatus::Connecting, "connecting"},
                                             {EndpointStatus::Live, "live"},
                                             {EndpointStatus::Background, "background"},
                                             {EndpointStatus::OutputPaused, "output_paused"},
                                             {EndpointStatus::Reconnecting, "reconnecting"},
                                             {EndpointStatus::AuthRequired, "auth_required"},
                                             {EndpointStatus::IdentityChanged, "identity_changed"},
                                             {EndpointStatus::Error, "error"}}};

}  // namespace

REMOTEWM_ENUM_IMPL(OsFamily, kOs)
REMOTEWM_ENUM_IMPL(Protocol, kProto)
REMOTEWM_ENUM_IMPL(SessionMode, kMode)
REMOTEWM_ENUM_IMPL(VisibilityTier, kTier)
REMOTEWM_ENUM_IMPL(DisplayPolicy, kDisplay)
REMOTEWM_ENUM_IMPL(FitMode, kFit)
REMOTEWM_ENUM_IMPL(PersistencePolicy, kPersist)
REMOTEWM_ENUM_IMPL(ControllerLockPolicy, kLock)
REMOTEWM_ENUM_IMPL(FingerprintPolicy, kFp)
REMOTEWM_ENUM_IMPL(AddressScope, kScope)
REMOTEWM_ENUM_IMPL(AuthType, kAuth)
REMOTEWM_ENUM_IMPL(ReauthPolicy, kReauth)
REMOTEWM_ENUM_IMPL(PolicyRule, kRule)
REMOTEWM_ENUM_IMPL(AudioPlaybackPolicy, kAudio)
REMOTEWM_ENUM_IMPL(Orientation, kOrient)
REMOTEWM_ENUM_IMPL(DesktopProjectionMode, kProjMode)
REMOTEWM_ENUM_IMPL(DesktopProviderType, kProvider)
REMOTEWM_ENUM_IMPL(PermissionState, kPerm)
REMOTEWM_ENUM_IMPL(IdentityStability, kStab)
REMOTEWM_ENUM_IMPL(ProjectionState, kProjState)
REMOTEWM_ENUM_IMPL(ProjectionRoute, kRoute)
REMOTEWM_ENUM_IMPL(AmbiguousSourcePolicy, kAmbig)
REMOTEWM_ENUM_IMPL(EndpointStatus, kStatus)

std::string_view toPascalString(SessionMode m) noexcept {
    switch (m) {
        case SessionMode::Session:
            return "Session";
        case SessionMode::ConsoleMirror:
            return "ConsoleMirror";
        case SessionMode::CurrentSessionShare:
            return "CurrentSessionShare";
        case SessionMode::Unknown:
            break;
    }
    return "Unknown";
}

std::string_view toPascalString(DesktopProjectionMode m) noexcept {
    switch (m) {
        case DesktopProjectionMode::ActiveOnly:
            return "ActiveOnly";
        case DesktopProjectionMode::Independent:
            return "Independent";
        case DesktopProjectionMode::DedicatedVirtualOutput:
            return "DedicatedVirtualOutput";
        case DesktopProjectionMode::Unsupported:
            break;
    }
    return "Unsupported";
}

std::string_view statusLabel(EndpointStatus s) noexcept {
    switch (s) {
        case EndpointStatus::Offline:
            return "Offline";
        case EndpointStatus::Sleeping:
            return "Sleeping";
        case EndpointStatus::Waking:
            return "Waking";
        case EndpointStatus::Probing:
            return "Probing";
        case EndpointStatus::Authenticating:
            return "Authenticating";
        case EndpointStatus::Connecting:
            return "Connecting";
        case EndpointStatus::Live:
            return "Live";
        case EndpointStatus::Background:
            return "Background";
        case EndpointStatus::OutputPaused:
            return "Output paused";
        case EndpointStatus::Reconnecting:
            return "Reconnecting";
        case EndpointStatus::AuthRequired:
            return "Authentication required";
        case EndpointStatus::IdentityChanged:
            return "Identity changed";
        case EndpointStatus::Error:
            break;
    }
    return "Error";
}

// ---- colour ----------------------------------------------------------------
std::string Rgb::toHex() const {
    char buf[8];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", r, g, b);
    return buf;
}

std::optional<Rgb> Rgb::parseHex(std::string_view s) {
    if (!s.empty() && s.front() == '#')
        s.remove_prefix(1);
    if (s.size() != 6)
        return std::nullopt;
    std::array<std::uint8_t, 3> v{};
    for (std::size_t i = 0; i < 6; ++i) {
        const char c = s[i];
        int d = 0;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            return std::nullopt;
        v[i / 2] = static_cast<std::uint8_t>(v[i / 2] * 16 + d);
    }
    return Rgb{v[0], v[1], v[2]};
}

Rgb hostColorPaletteEntry(std::size_t index) noexcept {
    // Distinct, mid-luminance hues that read on both light and dark chrome.
    static constexpr std::array<Rgb, kHostColorPaletteSize> kPalette{{
        {0x2f, 0x80, 0xed},
        {0xe0, 0x5a, 0x33},
        {0x27, 0xae, 0x60},
        {0x9b, 0x51, 0xe0},
        {0xe2, 0xa1, 0x1a},
        {0x16, 0xa0, 0x9a},
        {0xd6, 0x3d, 0x7c},
        {0x5c, 0x6b, 0xc0},
        {0x8d, 0xb6, 0x2b},
        {0xc7, 0x4a, 0x4a},
        {0x3a, 0xa6, 0xd0},
        {0xa6, 0x7c, 0x52},
    }};
    return kPalette[index % kPalette.size()];
}

Rgb autoHostColor(const EndpointId& id) noexcept {
    // FNV-1a over the UUID bytes: stable across processes and platforms
    // (std::hash is not guaranteed to be).
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (std::uint8_t b : id.value.bytes) {
        h ^= b;
        h *= 0x100000001b3ull;
    }
    return hostColorPaletteEntry(static_cast<std::size_t>(h % kHostColorPaletteSize));
}

Rgb hostColor(const Endpoint& e) noexcept {
    return e.colorOverride ? *e.colorOverride : autoHostColor(e.id);
}

std::vector<NetworkAddress> orderedAddresses(const Endpoint& e) {
    auto out = e.addresses;
    std::stable_sort(out.begin(), out.end(),
                     [](const NetworkAddress& a, const NetworkAddress& b) { return a.priority > b.priority; });
    return out;
}

std::uint16_t defaultPort(Protocol p) noexcept {
    switch (p) {
        case Protocol::Rdp:
            return 3389;
        case Protocol::Vnc:
            return 5900;
        case Protocol::Unknown:
            break;
    }
    return 0;
}

std::uint16_t effectivePort(const ConnectionProfile& p) noexcept {
    return p.port ? p.port : defaultPort(p.protocol);
}

bool credentialAllowedFor(const CredentialProfile& c, const EndpointId& id) noexcept {
    return std::find(c.allowedEndpoints.begin(), c.allowedEndpoints.end(), id) != c.allowedEndpoints.end();
}

bool projectionTransitionAllowed(ProjectionState from, ProjectionState to) noexcept {
    using S = ProjectionState;
    if (from == to)
        return false;
    // Any state may fall to Unbound (identity cannot be proven), Error,
    // Unavailable (provider gone) or Stopped (user stop releases resources).
    if (to == S::Unbound || to == S::Error || to == S::Stopped || to == S::Unavailable)
        return true;
    switch (from) {
        case S::Unavailable:
            return to == S::PermissionRequired || to == S::Ready;
        case S::PermissionRequired:
            return to == S::Ready;
        case S::Ready:
            return to == S::Starting || to == S::PermissionRequired || to == S::ReadyButInactive;
        case S::ReadyButInactive:
            return to == S::Starting || to == S::Ready || to == S::PermissionRequired;
        case S::Starting:
            return to == S::Live || to == S::PermissionRequired || to == S::ReadyButInactive;
        case S::Live:
            return to == S::Suspended || to == S::Stale || to == S::PermissionRequired;
        case S::Suspended:
            return to == S::Live || to == S::Starting || to == S::Stale || to == S::PermissionRequired;
        // Stale never jumps straight to Live without revalidation (§14.8).
        case S::Stale:
            return to == S::Starting || to == S::Ready || to == S::ReadyButInactive || to == S::PermissionRequired;
        case S::Error:
        case S::Unbound:
        case S::Stopped:
            return to == S::Ready || to == S::PermissionRequired;
    }
    return false;
}

}  // namespace remotewm::domain
