// Controller-side client for rws-companion (design §18.3, §31.2). Qt-free.
// Every call opens one short-lived TLS 1.3 connection and BLOCKS up to
// CompanionAddress::timeout: run it off the core event loop (rws::network::AsyncRunner).
//
// Trust model: both sides hold a self-signed Ed25519 certificate. enrol() pins the
// companion's certificate fingerprint (verified through a one-time enrolment code bound
// to the TLS channel); wake()/health() fail closed with IdentityMismatch if it changes.
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "rws/base/result.h"
#include "rws/wol/mac.h"

namespace rws::companion_client {

inline constexpr std::uint16_t kDefaultPort = 47810;

struct Identity {
    std::string certificatePem;  // public
    std::string privateKeyPem;   // SECRET: store in the vault, never log
};
// Creates the controller's per-device identity (self-signed Ed25519 certificate).
Result<Identity> generateIdentity(std::string_view controllerName);
// Lowercase hex SHA-256 of the DER certificate.
Result<std::string> certificateFingerprint(std::string_view certificatePem);

struct CompanionAddress {
    std::string host;
    std::uint16_t port = kDefaultPort;
    std::chrono::milliseconds timeout{5000};
};

enum class Scope {  // design §31.3; numeric values match companion.proto
    HealthRead = 1, RelayWake = 2, NotificationRead = 3, AudioCapture = 4, FileTransfer = 5, PowerActions = 6,
    ProcessJob = 7, SessionState = 8, VirtualDesktopEnumerate = 9, VirtualDesktopProject = 10, VirtualOutputManage = 11,
};
const char* toString(Scope) noexcept;

struct EnrolResult {
    std::string companionFingerprint;  // persist: this is the pin
    std::string companionId;
    std::string companionName;
    std::vector<Scope> grantedScopes;
};

struct HealthInfo {
    std::string companionId;
    std::string version;
    std::int64_t unixTimeMs = 0;  // companion clock, for skew diagnosis
    std::vector<Scope> grantedScopes;
    std::vector<Scope> implementedScopes;
};

// Packet EMISSION by the relay. Never evidence that the endpoint woke (WOL-002):
// follow up with rws::network probes.
struct WakeEmission {
    std::uint32_t packetsSent = 0;
    std::uint32_t packetsFailed = 0;
    std::uint32_t targets = 0;
};

struct WakeOptions {
    std::string endpointId;                               // optional, audit metadata on the relay
    std::chrono::milliseconds validity{15'000};           // request expiry
    std::optional<std::array<std::uint8_t, 16>> nonce;    // default: fresh random (override only in tests)
    std::optional<std::int64_t> issuedAtUnixMs;           // default: system clock
};

class Client {
public:
    // `pinnedCompanionFingerprint` is empty before enrolment.
    Client(CompanionAddress address, Identity identity, std::string pinnedCompanionFingerprint = {});

    // Errors: Unauthenticated (wrong/expired/used code, or companion failed to prove the code
    // => possible MITM), Unavailable/Timeout (network). On success the pin is stored in this
    // Client and returned for persistence.
    Result<EnrolResult> enrol(std::string_view enrolmentCode, std::string_view controllerName);

    // Errors: IdentityMismatch (pin changed), Unauthenticated (not enrolled), PermissionDenied
    // (scope not granted, MAC not allow-listed, or replayed nonce), InvalidArgument (stale/expired
    // timestamp or bad MAC), ResourceExhausted (rate limited), IoError (relay could not emit).
    Result<WakeEmission> wake(const wol::MacAddress& mac, const WakeOptions& options = {});
    Result<HealthInfo> health();
    // Asks for an operation in `scope` that has no dedicated call; an honest companion answers
    // Unsupported for everything it does not implement.
    Status requestScope(Scope scope);

    const std::string& pinnedCompanionFingerprint() const noexcept { return pin_; }

private:
    CompanionAddress address_;
    Identity identity_;
    std::string pin_;
};

}  // namespace rws::companion_client
