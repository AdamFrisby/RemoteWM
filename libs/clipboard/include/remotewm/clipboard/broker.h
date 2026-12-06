// Controller-owned clipboard broker (design §16, CLIP-001..006, Epic 2.7).
//
// Model: endpoints announce *offers* (metadata only, content fetched lazily). Nothing is
// ever broadcast: content reaches another endpoint only through an explicit requestPaste()
// that passes the trust-zone matrix. History is memory-only, bounded, zeroised on clear and
// cleared on controller lock. Audit records carry metadata only, never content or hashes.
// Not thread-safe: owned by a single core thread.
#pragma once
#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/clipboard/trust.h"

namespace remotewm::clipboard {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

// String whose storage is wiped before release.
class SecureText {
public:
    SecureText() = default;
    explicit SecureText(std::string_view v) : data_(v) {}
    SecureText(const SecureText&) = default;
    SecureText& operator=(const SecureText& o) {
        if (this != &o) {
            wipe();
            data_ = o.data_;
        }
        return *this;
    }
    SecureText(SecureText&& o) noexcept : data_(std::move(o.data_)) { o.wipe(); }
    SecureText& operator=(SecureText&& o) noexcept {
        if (this != &o) {
            wipe();
            data_ = std::move(o.data_);
            o.wipe();
        }
        return *this;
    }
    ~SecureText() { wipe(); }
    std::string_view view() const noexcept { return data_; }
    std::size_t size() const noexcept { return data_.size(); }
    bool empty() const noexcept { return data_.empty(); }
    void wipe() noexcept;

private:
    std::string data_;
};

// Salted digest used only for in-memory loop detection; never logged or audited.
struct ContentDigest {
    std::uint64_t a = 0, b = 0;
    bool operator==(const ContentDigest&) const = default;
};

// Origin token attached to every offer (§16.1, §16.4, CLIP-001).
struct OriginToken {
    EndpointId endpoint;
    SessionId session;
    TrustZone zone = TrustZone::Untrusted;
    TimePoint timestamp{};
    std::uint64_t sequence = 0;  // broker-assigned, monotonically increasing
    std::vector<ClipboardFormat> formats;
    std::uint64_t sizeBytes = 0;  // announced text size, 0 if unknown
    bool sensitive = false;       // sensitivity label if known
};

struct OfferAnnouncement {
    EndpointId endpoint;
    SessionId session;
    TrustZone zone = TrustZone::Untrusted;
    std::vector<ClipboardFormat> formats;
    std::uint64_t sizeBytes = 0;
    bool sensitive = false;
    // Present when the protocol delivers text eagerly (RFB ServerCutText). Otherwise the
    // owner fetches lazily and calls provideContent().
    std::optional<std::string_view> inlineText;
};

using EntryId = std::uint64_t;

enum class OfferDisposition : std::uint8_t {
    Accepted,             // became the current broker item
    AcceptedNoText,       // only rich/file formats: recorded as metadata, not pasteable in P0
    SuppressedEcho,       // our own delivery coming back from its target (§16.4)
    SuppressedDuplicate,  // unchanged re-announcement from the same origin (debounce)
    RejectedTooLarge,
};
const char* toString(OfferDisposition) noexcept;

struct OfferResult {
    OfferDisposition disposition = OfferDisposition::Accepted;
    EntryId entry = 0;  // valid for Accepted/AcceptedNoText/SuppressedDuplicate
    bool needsContentFetch = false;
};

struct PasteTarget {
    EndpointId endpoint;
    SessionId session;
    TrustZone zone = TrustZone::Untrusted;
};

enum class PasteStatus : std::uint8_t {
    Delivered,          // text holds what to send to the target
    NeedsConfirmation,  // re-call with confirmed=true after the user approved
    Denied,
    ContentNotFetched,     // owner must fetch from origin, provideContent(), then retry
    SuppressedSameOrigin,  // target already holds this content (it is the origin)
    Unsupported,           // rich formats / files in P0
};
const char* toString(PasteStatus) noexcept;

struct PasteOutcome {
    PasteStatus status = PasteStatus::Denied;
    TransferDecision decision;
    OriginToken origin;  // show origin when decision.crossesZones
    SecureText text;     // only for Delivered
};

// Metadata-only audit record (CLIP-006): no content, no content hash.
struct AuditRecord {
    enum class Action : std::uint8_t { Offer, Paste, Clear, LockClear, Expire };
    Action action = Action::Offer;
    TimePoint time{};
    std::uint64_t sequence = 0;
    EndpointId originEndpoint;
    EndpointId targetEndpoint;  // nil unless Paste
    TrustZone originZone = TrustZone::Untrusted;
    TrustZone targetZone = TrustZone::Untrusted;
    std::string outcome;  // toString(OfferDisposition|PasteStatus) or count
    std::uint64_t sizeBytes = 0;
    std::vector<ClipboardFormat> formats;
    std::string toJson() const;  // diagnostics-safe
};
const char* toString(AuditRecord::Action) noexcept;

struct BrokerConfig {
    TrustPolicy policy;
    std::size_t maxHistoryEntries = 16;
    std::size_t maxHistoryBytes = 4u << 20;
    std::size_t maxAuditRecords = 256;
    std::chrono::milliseconds entryExpiry{std::chrono::minutes(30)};
    std::chrono::milliseconds sensitiveExpiry{std::chrono::seconds(60)};
    std::chrono::milliseconds echoWindow{std::chrono::seconds(10)};
    bool clearOnControllerLock = true;  // false: only sensitive entries are cleared on lock
};

struct EntryInfo {  // content-free view for UI pickers and diagnostics
    EntryId id = 0;
    OriginToken origin;
    bool contentAvailable = false;
    bool textPasteable = false;
    TimePoint expiresAt{};
};

class ClipboardBroker {
public:
    explicit ClipboardBroker(BrokerConfig config = {});
    ~ClipboardBroker();
    ClipboardBroker(const ClipboardBroker&) = delete;
    ClipboardBroker& operator=(const ClipboardBroker&) = delete;

    const BrokerConfig& config() const noexcept { return config_; }
    void setPolicy(TrustPolicy policy) { config_.policy = std::move(policy); }

    // Remote/local clipboard changed on an endpoint. Never forwards anything anywhere.
    OfferResult announceOffer(const OfferAnnouncement&, TimePoint now);
    // Lazily fetched text for an entry. May reveal the offer to be an echo (entry dropped,
    // returns SuppressedEcho) or too large.
    Result<OfferDisposition> provideContent(EntryId, std::string_view text, TimePoint now);

    // Explicit paste (§16.2 step 3). entry==0 means the current item.
    Result<PasteOutcome> requestPaste(EntryId entry, const PasteTarget&, bool confirmed, TimePoint now,
                                      ClipboardFormat format = ClipboardFormat::PlainText);

    std::optional<EntryInfo> current() const;
    std::vector<EntryInfo> history() const;  // newest first, content-free
    std::size_t historyBytes() const noexcept { return bytes_; }

    void expire(TimePoint now);
    std::size_t clearAll(TimePoint now);            // "clear broker" command (§16.7)
    std::size_t onControllerLocked(TimePoint now);  // per config
    void forgetEndpoint(EndpointId);                // endpoint removed/disconnected

    const std::deque<AuditRecord>& audit() const noexcept { return audit_; }
    std::string diagnosticsJson() const;  // content-free state dump

private:
    struct Entry {
        EntryId id = 0;
        OriginToken origin;
        SecureText text;
        bool hasContent = false;
        bool hasText = false;
        ContentDigest digest;
        TimePoint expiresAt{};
    };
    struct Delivery {
        ContentDigest digest;
        std::uint64_t size = 0;
        TimePoint at{};
    };

    ContentDigest digestOf(std::string_view) const noexcept;
    Entry* find(EntryId);
    void erase(EntryId);
    void trim();
    bool isEcho(EndpointId, const ContentDigest&, TimePoint) const;
    void record(AuditRecord);

    BrokerConfig config_;
    std::deque<Entry> entries_;  // oldest first
    std::unordered_map<EndpointId, Delivery> delivered_;
    std::deque<AuditRecord> audit_;
    std::size_t bytes_ = 0;
    std::uint64_t sequence_ = 0;
    std::uint64_t salt_[2]{};
};

}  // namespace remotewm::clipboard
