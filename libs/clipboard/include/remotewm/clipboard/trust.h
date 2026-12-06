// Trust zones and the cross-zone transfer policy matrix (design §16.3, CLIP-003).
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace remotewm::clipboard {

enum class TrustZone : std::uint8_t { Personal, Work, Production, Lab, Untrusted };
inline constexpr std::size_t kTrustZoneCount = 5;
const char* toString(TrustZone) noexcept;
std::optional<TrustZone> parseTrustZone(std::string_view) noexcept;

enum class ClipboardFormat : std::uint8_t { PlainText, Html, Rtf, Image, FileList, Other };
const char* toString(ClipboardFormat) noexcept;

enum class TransferVerdict : std::uint8_t { Allow, RequireConfirmation, Deny };
const char* toString(TransferVerdict) noexcept;

// One cell of the matrix.
struct TransferRule {
    TransferVerdict verdict = TransferVerdict::Deny;
    bool sanitise = false;  // strip control characters; plain text only (Untrusted -> any)
    auto operator<=>(const TransferRule&) const = default;
};

struct TransferDecision {
    TransferVerdict verdict = TransferVerdict::Deny;
    std::string reason;          // stable, content-free explanation (safe for audit/UI)
    bool sanitise = false;
    bool crossesZones = false;   // UI MUST show origin when true (§16.2 step 4)
    bool unsupportedFormat = false;
    bool allowed() const noexcept { return verdict == TransferVerdict::Allow; }
};

// User-configurable matrix [origin][target]. secureDefaults() is the offered default.
class TrustPolicy {
public:
    TrustPolicy();  // == secureDefaults()
    static TrustPolicy secureDefaults();
    static TrustPolicy denyAll();

    void set(TrustZone origin, TrustZone target, TransferRule rule) noexcept;
    void set(TrustZone origin, TrustZone target, TransferVerdict verdict) noexcept;
    TransferRule rule(TrustZone origin, TrustZone target) const noexcept;

    std::size_t maxTextBytes = 1u << 20;  // CLIP-005
private:
    struct NoInit {};
    explicit TrustPolicy(NoInit) noexcept {}
    std::array<std::array<TransferRule, kTrustZoneCount>, kTrustZoneCount> matrix_{};
};

struct TransferParty {
    TrustZone zone = TrustZone::Untrusted;
};

// Pure decision function. P0: only PlainText is transferable; every other format is
// Deny with unsupportedFormat=true (§16.5/16.6 are P1).
TransferDecision evaluateTransfer(TrustZone origin, TrustZone target, const TrustPolicy& policy,
                                  ClipboardFormat format = ClipboardFormat::PlainText,
                                  std::size_t sizeBytes = 0);

// Sanitiser used when a rule says so: drops C0/C1 control characters except \n and \t,
// drops bidi override/isolate characters and invalid UTF-8.
std::string sanitisePlainText(std::string_view utf8);

}  // namespace remotewm::clipboard
