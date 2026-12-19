// remotewm-companion persistent state and scopes: enrolled controllers (pinned certificate fingerprints + scopes),
// one-time enrolment codes, the endpoint's own TLS identity, the audit log. Portable (POSIX and Windows);
// shared by remotewm-companion and remotewm-host (hosts/remotewm-host). Split out of relay.h so that it does not pull
// in libs/wol or libs/projection.
#pragma once
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "remotewm/base/result.h"
#include "tls.h"

namespace remotewm::companion {

// Scope names used in the CLI/state files; numeric values are companion.proto Scope.
inline constexpr int kScopeCount = 15;
const char* scopeName(int scope) noexcept;
int scopeFromName(std::string_view name) noexcept;  // 0 if unknown
// Parses a comma separated scope list. Besides the canonical names it accepts the group
// alias "projection" = vdesktop.enumerate + vdesktop.project + voutput.manage.
Result<std::vector<int>> parseScopeList(std::string_view list);
bool scopeImplemented(int scope) noexcept;

struct Controller {
    std::string fingerprint;
    std::string name;
    std::vector<int> scopes;
    std::int64_t enrolledAtUnixMs = 0;
    bool has(int scope) const;
};

// Files (all 0600 inside a 0700 directory): cert.pem, key.pem, companion_id,
// controllers.json, pending_enrolments.json, audit.log. Cross-process safe via flock.
class StateStore {
public:
    using ScopePredicate = bool (*)(int scope) noexcept;
    // `implemented` decides which scopes createEnrolmentCode() may grant (default: this companion's set;
    // remotewm-host passes its own, smaller set).
    explicit StateStore(std::filesystem::path dir, ScopePredicate implemented = scopeImplemented);
    Status init(const std::string& companionName);

    const tls::Identity& identity() const noexcept { return identity_; }
    const std::string& companionId() const noexcept { return companionId_; }
    const std::string& fingerprint() const noexcept { return fingerprint_; }
    const std::filesystem::path& dir() const noexcept { return dir_; }

    Result<std::vector<Controller>> controllers() const;
    Result<Controller> findController(const std::string& fingerprint) const;  // NotFound
    Status revokeController(const std::string& fingerprintPrefix);

    // Returns the one-time code to show to the user (never stored: only its derived key is).
    Result<std::string> createEnrolmentCode(const std::vector<int>& scopes, std::chrono::seconds ttl,
                                            std::int64_t nowUnixMs);
    // Consumes a matching one-time code. Failed proofs are rate-limited per peer address.
    Result<Controller> completeEnrolment(const tls::Bytes32& exporter, std::string_view clientProof,
                                         const std::string& controllerFingerprint, const std::string& controllerName,
                                         std::int64_t nowUnixMs, std::string_view peerAddress,
                                         tls::Bytes32& serverProofOut);

    void audit(const std::string& jsonLine) const;

private:
    struct EnrolFailures {
        std::int64_t expiresAtMs;
        unsigned count;
    };
    std::mutex enrolMutex_;
    std::unordered_map<std::string, EnrolFailures> enrolFailures_;
    std::filesystem::path dir_;
    ScopePredicate implemented_;
    tls::Identity identity_;
    std::string companionId_;
    std::string fingerprint_;
};

}  // namespace remotewm::companion
