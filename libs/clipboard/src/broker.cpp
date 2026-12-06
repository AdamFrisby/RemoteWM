#include "remotewm/clipboard/broker.h"

#include <algorithm>
#include <cstring>
#include <random>

#include "remotewm/base/platform.h"

namespace remotewm::clipboard {

void SecureText::wipe() noexcept {
    if (!data_.empty() || data_.capacity() > 0) {
        data_.resize(data_.capacity());
        platform::secureZero(data_.data(), data_.size());
    }
    data_.clear();
}

const char* toString(OfferDisposition d) noexcept {
    switch (d) {
        case OfferDisposition::Accepted:
            return "accepted";
        case OfferDisposition::AcceptedNoText:
            return "accepted_no_text";
        case OfferDisposition::SuppressedEcho:
            return "suppressed_echo";
        case OfferDisposition::SuppressedDuplicate:
            return "suppressed_duplicate";
        case OfferDisposition::RejectedTooLarge:
            return "rejected_too_large";
    }
    return "unknown";
}
const char* toString(PasteStatus s) noexcept {
    switch (s) {
        case PasteStatus::Delivered:
            return "delivered";
        case PasteStatus::NeedsConfirmation:
            return "needs_confirmation";
        case PasteStatus::Denied:
            return "denied";
        case PasteStatus::ContentNotFetched:
            return "content_not_fetched";
        case PasteStatus::SuppressedSameOrigin:
            return "suppressed_same_origin";
        case PasteStatus::Unsupported:
            return "unsupported";
    }
    return "unknown";
}
const char* toString(AuditRecord::Action a) noexcept {
    switch (a) {
        case AuditRecord::Action::Offer:
            return "offer";
        case AuditRecord::Action::Paste:
            return "paste";
        case AuditRecord::Action::Clear:
            return "clear";
        case AuditRecord::Action::LockClear:
            return "lock_clear";
        case AuditRecord::Action::Expire:
            return "expire";
    }
    return "unknown";
}

std::string AuditRecord::toJson() const {
    std::string j = "{\"action\":\"";
    j += toString(action);
    j += "\",\"seq\":" + std::to_string(sequence);
    j += ",\"origin_endpoint\":\"" + originEndpoint.toString() + "\"";
    j += ",\"origin_zone\":\"" + std::string(toString(originZone)) + "\"";
    if (action == Action::Paste) {
        j += ",\"target_endpoint\":\"" + targetEndpoint.toString() + "\"";
        j += ",\"target_zone\":\"" + std::string(toString(targetZone)) + "\"";
    }
    j += ",\"outcome\":\"" + outcome + "\",\"size\":" + std::to_string(sizeBytes) + ",\"formats\":[";
    for (std::size_t i = 0; i < formats.size(); ++i) {
        if (i)
            j += ',';
        j += '"';
        j += toString(formats[i]);
        j += '"';
    }
    j += "]}";
    return j;
}

ClipboardBroker::ClipboardBroker(BrokerConfig config) : config_(std::move(config)) {
    std::random_device rd;
    for (auto& s : salt_)
        s = (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
}

ClipboardBroker::~ClipboardBroker() {
    for (auto& e : entries_)
        e.text.wipe();
}

ContentDigest ClipboardBroker::digestOf(std::string_view t) const noexcept {
    auto fnv = [&t](std::uint64_t seed) {
        std::uint64_t h = 0xcbf29ce484222325ull ^ seed;
        for (unsigned char c : t) {
            h ^= c;
            h *= 0x100000001b3ull;
        }
        h ^= t.size();
        h *= 0x100000001b3ull;
        return h;
    };
    return ContentDigest{fnv(salt_[0]), fnv(salt_[1] | 1)};
}

ClipboardBroker::Entry* ClipboardBroker::find(EntryId id) {
    for (auto& e : entries_)
        if (e.id == id)
            return &e;
    return nullptr;
}

void ClipboardBroker::erase(EntryId id) {
    auto it = std::find_if(entries_.begin(), entries_.end(), [id](const Entry& e) { return e.id == id; });
    if (it == entries_.end())
        return;
    bytes_ -= it->text.size();
    it->text.wipe();
    entries_.erase(it);
}

void ClipboardBroker::trim() {
    while (!entries_.empty() && (entries_.size() > config_.maxHistoryEntries || bytes_ > config_.maxHistoryBytes)) {
        erase(entries_.front().id);
    }
}

bool ClipboardBroker::isEcho(EndpointId ep, const ContentDigest& d, TimePoint now) const {
    auto it = delivered_.find(ep);
    return it != delivered_.end() && it->second.digest == d && now - it->second.at <= config_.echoWindow;
}

void ClipboardBroker::record(AuditRecord r) {
    audit_.push_back(std::move(r));
    while (audit_.size() > config_.maxAuditRecords)
        audit_.pop_front();
}

OfferResult ClipboardBroker::announceOffer(const OfferAnnouncement& a, TimePoint now) {
    expire(now);
    OfferResult res;
    AuditRecord rec;
    rec.action = AuditRecord::Action::Offer;
    rec.time = now;
    rec.originEndpoint = a.endpoint;
    rec.originZone = a.zone;
    rec.formats = a.formats;
    const std::uint64_t size = a.inlineText ? a.inlineText->size() : a.sizeBytes;
    rec.sizeBytes = size;
    auto finish = [&](OfferDisposition d) {
        res.disposition = d;
        rec.sequence = sequence_;
        rec.outcome = toString(d);
        record(std::move(rec));
        return res;
    };
    if (size > config_.policy.maxTextBytes)
        return finish(OfferDisposition::RejectedTooLarge);

    const bool hasText = std::find(a.formats.begin(), a.formats.end(), ClipboardFormat::PlainText) != a.formats.end() ||
                         a.inlineText.has_value();
    std::optional<ContentDigest> digest;
    if (a.inlineText) {
        digest = digestOf(*a.inlineText);
        if (isEcho(a.endpoint, *digest, now))
            return finish(OfferDisposition::SuppressedEcho);
        // Unchanged re-announcement from the same origin: do not create a new item.
        if (!entries_.empty()) {
            auto& last = entries_.back();
            if (last.origin.endpoint == a.endpoint && last.hasContent && last.digest == *digest) {
                res.entry = last.id;
                return finish(OfferDisposition::SuppressedDuplicate);
            }
        }
    }

    Entry e;
    e.id = ++sequence_;
    e.origin.endpoint = a.endpoint;
    e.origin.session = a.session;
    e.origin.zone = a.zone;
    e.origin.timestamp = now;
    e.origin.sequence = e.id;
    e.origin.formats = a.formats;
    if (a.inlineText && !hasText)
        e.origin.formats.push_back(ClipboardFormat::PlainText);
    e.origin.sizeBytes = size;
    e.origin.sensitive = a.sensitive;
    e.hasText = hasText;
    e.expiresAt = now + (a.sensitive ? config_.sensitiveExpiry : config_.entryExpiry);
    if (a.inlineText) {
        e.text = SecureText(*a.inlineText);
        e.hasContent = true;
        e.digest = *digest;
        bytes_ += e.text.size();
    }
    res.entry = e.id;
    res.needsContentFetch = hasText && !e.hasContent;
    entries_.push_back(std::move(e));
    trim();
    return finish(hasText ? OfferDisposition::Accepted : OfferDisposition::AcceptedNoText);
}

Result<OfferDisposition> ClipboardBroker::provideContent(EntryId id, std::string_view text, TimePoint now) {
    Entry* e = find(id);
    if (!e)
        return fail(ErrorCode::NotFound, "clipboard entry no longer exists");
    if (!e->hasText)
        return fail(ErrorCode::Unsupported, "entry has no plain-text format");
    if (e->hasContent)
        return fail(ErrorCode::AlreadyExists, "content already provided");
    if (text.size() > config_.policy.maxTextBytes) {
        erase(id);
        return OfferDisposition::RejectedTooLarge;
    }
    const ContentDigest d = digestOf(text);
    if (isEcho(e->origin.endpoint, d, now)) {
        erase(id);  // our own paste coming back: never becomes a broker item
        return OfferDisposition::SuppressedEcho;
    }
    if (entries_.size() >= 2 && e == &entries_.back()) {
        const Entry& prev = entries_[entries_.size() - 2];
        if (prev.origin.endpoint == e->origin.endpoint && prev.hasContent && prev.digest == d) {
            erase(id);  // unchanged re-announcement (format renegotiation debounce)
            return OfferDisposition::SuppressedDuplicate;
        }
    }
    e->text = SecureText(text);
    e->hasContent = true;
    e->digest = d;
    e->origin.sizeBytes = text.size();
    bytes_ += text.size();
    trim();
    return OfferDisposition::Accepted;
}

Result<PasteOutcome> ClipboardBroker::requestPaste(EntryId id, const PasteTarget& target, bool confirmed, TimePoint now,
                                                   ClipboardFormat format) {
    expire(now);
    Entry* e = id == 0 ? (entries_.empty() ? nullptr : &entries_.back()) : find(id);
    if (!e)
        return fail(ErrorCode::NotFound, "no clipboard item available");

    PasteOutcome out;
    out.origin = e->origin;
    AuditRecord rec;
    rec.action = AuditRecord::Action::Paste;
    rec.time = now;
    rec.sequence = e->id;
    rec.originEndpoint = e->origin.endpoint;
    rec.originZone = e->origin.zone;
    rec.targetEndpoint = target.endpoint;
    rec.targetZone = target.zone;
    rec.sizeBytes = e->origin.sizeBytes;
    rec.formats = {format};
    auto finish = [&](PasteStatus s) -> Result<PasteOutcome> {
        out.status = s;
        rec.outcome = toString(s);
        record(std::move(rec));
        return std::move(out);
    };

    out.decision = evaluateTransfer(e->origin.zone, target.zone, config_.policy, format, e->origin.sizeBytes);
    if (out.decision.unsupportedFormat || !e->hasText) {
        out.decision.verdict = TransferVerdict::Deny;
        out.decision.unsupportedFormat = true;
        if (out.decision.reason.empty() || !e->hasText)
            out.decision.reason = "only plain text can be transferred in this release";
        return finish(PasteStatus::Unsupported);
    }
    if (target.endpoint == e->origin.endpoint) {
        out.decision.reason = "target is the origin of this item";
        return finish(PasteStatus::SuppressedSameOrigin);  // §16.4: never return an update to its origin
    }
    if (out.decision.verdict == TransferVerdict::Deny)
        return finish(PasteStatus::Denied);
    if (out.decision.verdict == TransferVerdict::RequireConfirmation && !confirmed)
        return finish(PasteStatus::NeedsConfirmation);
    if (!e->hasContent)
        return finish(PasteStatus::ContentNotFetched);

    std::string payload = out.decision.sanitise ? sanitisePlainText(e->text.view()) : std::string(e->text.view());
    out.text = SecureText(payload);
    platform::secureZero(payload.data(), payload.size());
    // Remember what the target now holds so its echo is recognised.
    delivered_[target.endpoint] = Delivery{digestOf(out.text.view()), out.text.size(), now};
    return finish(PasteStatus::Delivered);
}

std::optional<EntryInfo> ClipboardBroker::current() const {
    if (entries_.empty())
        return std::nullopt;
    const auto& e = entries_.back();
    return EntryInfo{e.id, e.origin, e.hasContent, e.hasText, e.expiresAt};
}

std::vector<EntryInfo> ClipboardBroker::history() const {
    std::vector<EntryInfo> v;
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it)
        v.push_back(EntryInfo{it->id, it->origin, it->hasContent, it->hasText, it->expiresAt});
    return v;
}

void ClipboardBroker::expire(TimePoint now) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < entries_.size();) {
        if (entries_[i].expiresAt <= now) {
            erase(entries_[i].id);
            ++n;
        } else
            ++i;
    }
    for (auto it = delivered_.begin(); it != delivered_.end();)
        it = (now - it->second.at > config_.echoWindow) ? delivered_.erase(it) : std::next(it);
    if (n) {
        AuditRecord r;
        r.action = AuditRecord::Action::Expire;
        r.time = now;
        r.outcome = std::to_string(n);
        record(std::move(r));
    }
}

std::size_t ClipboardBroker::clearAll(TimePoint now) {
    const std::size_t n = entries_.size();
    for (auto& e : entries_)
        e.text.wipe();
    entries_.clear();
    delivered_.clear();
    bytes_ = 0;
    AuditRecord r;
    r.action = AuditRecord::Action::Clear;
    r.time = now;
    r.outcome = std::to_string(n);
    record(std::move(r));
    return n;
}

std::size_t ClipboardBroker::onControllerLocked(TimePoint now) {
    std::size_t n = 0;
    if (config_.clearOnControllerLock) {
        n = entries_.size();
        for (auto& e : entries_)
            e.text.wipe();
        entries_.clear();
        bytes_ = 0;
    } else {
        for (std::size_t i = 0; i < entries_.size();) {
            if (entries_[i].origin.sensitive) {
                erase(entries_[i].id);
                ++n;
            } else
                ++i;
        }
    }
    delivered_.clear();
    AuditRecord r;
    r.action = AuditRecord::Action::LockClear;
    r.time = now;
    r.outcome = std::to_string(n);
    record(std::move(r));
    return n;
}

void ClipboardBroker::forgetEndpoint(EndpointId ep) {
    delivered_.erase(ep);
    for (std::size_t i = 0; i < entries_.size();) {
        if (entries_[i].origin.endpoint == ep)
            erase(entries_[i].id);
        else
            ++i;
    }
}

std::string ClipboardBroker::diagnosticsJson() const {
    std::string j =
        "{\"entries\":" + std::to_string(entries_.size()) + ",\"bytes\":" + std::to_string(bytes_) + ",\"audit\":[";
    for (std::size_t i = 0; i < audit_.size(); ++i) {
        if (i)
            j += ',';
        j += audit_[i].toJson();
    }
    j += "]}";
    return j;
}

}  // namespace remotewm::clipboard
