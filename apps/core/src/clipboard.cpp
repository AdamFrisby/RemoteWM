// Clipboard brokerage (design §16, CLIP-001..006). The broker (libs/clipboard) owns every
// decision; core moves offers and text between workers, the shell's controller-local
// clipboard and the broker. Nothing is ever broadcast: text reaches a target only through an
// explicit paste that passes the trust-zone matrix. Contents are never logged or audited.
#include "core.h"
#include "persist.h"
#include "rws/base/log.h"
#include "rws/ipc/auth.h"
#include "rws/vault/secure_buffer.h"

namespace rws::core {

namespace {
std::string entryBytes(clipboard::EntryId entry) {
    std::string id(16, '\0');
    for (int i = 0; i < 8; ++i) id[static_cast<std::size_t>(i)] = static_cast<char>((entry >> (8 * i)) & 0xff);
    return id;
}
clipboard::EntryId entryFromBytes(const std::string& id) {
    if (id.size() != 16) return 0;
    clipboard::EntryId e = 0;
    for (int i = 0; i < 8; ++i) e |= static_cast<clipboard::EntryId>(static_cast<unsigned char>(id[static_cast<std::size_t>(i)])) << (8 * i);
    return e;
}
v1::TrustZone protoZone(clipboard::TrustZone z) {
    switch (z) {
        case clipboard::TrustZone::Personal: return v1::TRUST_ZONE_PERSONAL;
        case clipboard::TrustZone::Work: return v1::TRUST_ZONE_WORK;
        case clipboard::TrustZone::Production: return v1::TRUST_ZONE_RESTRICTED;
        case clipboard::TrustZone::Lab: return v1::TRUST_ZONE_CUSTOM;
        default: return v1::TRUST_ZONE_UNTRUSTED;
    }
}
std::vector<clipboard::ClipboardFormat> formatsOf(const v1::ClipboardOffer& offer) {
    std::vector<clipboard::ClipboardFormat> out;
    for (const auto& f : offer.formats()) {
        switch (f.format()) {
            case v1::CLIPBOARD_FORMAT_TEXT_UTF8: out.push_back(clipboard::ClipboardFormat::PlainText); break;
            case v1::CLIPBOARD_FORMAT_HTML: out.push_back(clipboard::ClipboardFormat::Html); break;
            case v1::CLIPBOARD_FORMAT_IMAGE_PNG: out.push_back(clipboard::ClipboardFormat::Image); break;
            case v1::CLIPBOARD_FORMAT_FILE_LIST: out.push_back(clipboard::ClipboardFormat::FileList); break;
            default: out.push_back(clipboard::ClipboardFormat::Other); break;
        }
    }
    return out;
}
}  // namespace

clipboard::TrustZone Core::zoneOf(const std::string& endpointKey) const {
    auto it = endpoints_.find(endpointKey);
    if (it == endpoints_.end()) return clipboard::TrustZone::Untrusted;
    switch (it->second.trust_zone()) {
        case v1::TRUST_ZONE_PERSONAL: return clipboard::TrustZone::Personal;
        case v1::TRUST_ZONE_WORK: return clipboard::TrustZone::Work;
        case v1::TRUST_ZONE_RESTRICTED: return clipboard::TrustZone::Production;
        case v1::TRUST_ZONE_CUSTOM: return clipboard::TrustZone::Lab;
        default: return clipboard::TrustZone::Untrusted;
    }
}

// ---------------- remote (worker) side ----------------

void Core::onWorkerClipboardOffer(SessionRt& s, const v1::ClipboardOffer& offer) {
    if (shieldActive() || offer.formats_size() > 16 || offer.offer_id().size() > 64) return;
    clipboard::OfferAnnouncement ann;
    ann.endpoint = persist::idFromBytes<EndpointId>(s.endpointKey);
    ann.session = s.id;
    ann.zone = zoneOf(s.endpointKey);
    ann.sizeBytes = offer.total_size_bytes();
    ann.sensitive = offer.sensitive();
    ann.formats = formatsOf(offer);
    const auto r = broker_.announceOffer(ann, clipboard::Clock::now());
    count(std::string("clipboard_offer_") + clipboard::toString(r.disposition));
    if (r.disposition != clipboard::OfferDisposition::Accepted &&
        r.disposition != clipboard::OfferDisposition::AcceptedNoText)
        return;
    offers_[r.entry] = OfferRef{r.entry, s.key, offer.offer_id(), 0};
    while (offers_.size() > 64) offers_.erase(offers_.begin());
    if (r.needsContentFetch) {
        v1::CoreToWorker m;
        auto* q = m.mutable_clipboard_request();
        q->set_offer_id(offer.offer_id());
        q->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
        q->set_max_bytes(broker_.config().policy.maxTextBytes);
        sendToWorker(s, m);
    }
    v1::StateEvent ev;  // origin-tagged, content-free (CLIP-001)
    auto* o = ev.mutable_clipboard_offer();
    o->set_offer_id(entryBytes(r.entry));
    o->set_origin_session_id(s.key);
    o->set_origin_endpoint_id(s.endpointKey);
    *o->mutable_formats() = offer.formats();
    if (auto it = endpoints_.find(s.endpointKey); it != endpoints_.end()) {
        o->set_trust_zone(it->second.trust_zone());
        o->set_trust_zone_name(it->second.trust_zone_name());
    }
    o->set_total_size_bytes(offer.total_size_bytes());
    o->set_sensitive(offer.sensitive());
    o->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
    broadcast(std::move(ev));
}

void Core::onWorkerClipboardData(SessionRt& s, const v1::ClipboardData& data) {
    if (data.error().code() != v1::ERROR_CODE_OK) return;
    for (auto& [entry, ref] : offers_) {
        if (ref.sessionKey != s.key || ref.workerOfferId != data.offer_id()) continue;
        auto r = broker_.provideContent(entry, data.data(), clipboard::Clock::now());
        // The fetched text may reveal the offer to be our own delivery coming back (§16.4).
        if (r && *r == clipboard::OfferDisposition::SuppressedEcho) count("clipboard_offer_suppressed_echo");
        else count(r ? "clipboard_content_fetched" : "clipboard_content_rejected");
        if (!r || *r != clipboard::OfferDisposition::Accepted) offers_.erase(entry);
        return;
    }
}

void Core::onWorkerClipboardRequest(SessionRt& s, const v1::ClipboardRequest& req) {
    v1::CoreToWorker m;
    auto* d = m.mutable_clipboard_data();
    d->set_offer_id(req.offer_id());
    d->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    auto it = deliveries_.find(req.offer_id());
    if (it == deliveries_.end() || it->second.targetSession != s.key || shieldActive() ||
        req.format() != v1::CLIPBOARD_FORMAT_TEXT_UTF8) {
        d->mutable_error()->set_code(v1::ERROR_CODE_NOT_FOUND);
        d->mutable_error()->set_message("no clipboard delivery pending for this session");
        sendToWorker(s, m);
        return;
    }
    d->set_data(std::string(it->second.text.view()));
    sendToWorker(s, m);
    vault::secureZero(d->mutable_data()->data(), d->data().size());
    deliveries_.erase(it);
    count("clipboard_deliveries");
}

// ---------------- explicit paste ----------------

std::uint64_t Core::askClipboardConfirmation(const clipboard::PasteOutcome& out, clipboard::EntryId entry,
                                             const std::string& targetSessionKey, const std::string& targetEndpointKey,
                                             clipboard::TrustZone targetZone) {
    const qint64 now = uptime_.elapsed();
    std::erase_if(confirms_, [&](const auto& kv) { return kv.second.deadlineMs < now; });
    while (confirms_.size() >= 16) confirms_.erase(confirms_.begin());
    const std::uint64_t id = ++confirmSeq_;
    confirms_[id] = PendingConfirm{entry, targetSessionKey, now + options_.clipboardConfirmTimeoutMs};
    count("clipboard_confirmations_requested");
    v1::StateEvent ev;
    auto* c = ev.mutable_clipboard_confirmation();
    c->set_request_id(id);
    c->set_target_session_id(targetSessionKey);
    c->set_target_endpoint_id(targetEndpointKey);
    if (!out.origin.endpoint.isNil()) c->set_origin_endpoint_id(out.origin.endpoint.value.toBytes());
    c->set_origin_zone(clipboard::toString(out.origin.zone));
    c->set_target_zone(clipboard::toString(targetZone));
    c->set_size_bytes(out.origin.sizeBytes);
    c->set_reason(out.decision.reason);
    c->set_expires_in_ms(static_cast<std::uint32_t>(options_.clipboardConfirmTimeoutMs));
    broadcast(std::move(ev));
    return id;
}

Status Core::pasteToSession(SessionRt& s, clipboard::EntryId entry, bool confirmed, ResultMap* result) {
    clipboard::PasteTarget target{persist::idFromBytes<EndpointId>(s.endpointKey), s.id, zoneOf(s.endpointKey)};
    auto out = broker_.requestPaste(entry, target, confirmed, clipboard::Clock::now());
    if (!out) return std::unexpected(out.error());
    (*result)["status"] = clipboard::toString(out->status);
    (*result)["origin_zone"] = clipboard::toString(out->origin.zone);
    (*result)["target_zone"] = clipboard::toString(target.zone);
    count(std::string("clipboard_paste_") + clipboard::toString(out->status));
    switch (out->status) {
        case clipboard::PasteStatus::Delivered: {
            auto id = ipc::generateToken(16);
            if (!id) return std::unexpected(id.error());
            v1::CoreToWorker m;
            auto* o = m.mutable_offer_clipboard();
            o->set_offer_id(*id);
            if (!out->origin.endpoint.isNil()) o->set_origin_endpoint_id(out->origin.endpoint.value.toBytes());
            auto* f = o->add_formats();
            f->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
            f->set_size_bytes(out->text.size());
            o->set_total_size_bytes(out->text.size());
            const std::uint64_t size = out->text.size();
            deliveries_.clear();  // one pending delivery at a time
            deliveries_[*id] = Delivery{std::move(out->text), s.key};
            if (!sendToWorker(s, m)) return fail(ErrorCode::Unavailable, "worker not reachable");
            if (out->decision.crossesZones)  // §32.6: metadata only — zones, format, size; never content or a hash
                audit(storage::AuditEventType::ClipboardCrossZone, "clipboard.crossed_zone", s.endpointKey, s.key,
                      {{"source_zone", clipboard::toString(out->origin.zone)},
                       {"target_zone", clipboard::toString(target.zone)},
                       {"format", "text"},
                       {"byte_count", std::to_string(size)},
                       {"confirmed", confirmed ? "true" : "false"}});
            return {};
        }
        case clipboard::PasteStatus::NeedsConfirmation: {
            const auto id = askClipboardConfirmation(*out, entry, s.key, s.endpointKey, target.zone);
            (*result)["status"] = "needs_confirmation";  // answer with clipboard.confirm (or re-invoke with confirm=true)
            (*result)["request"] = std::to_string(id);
            (*result)["accepted"] = "false";
            notify("warning", "Clipboard paste crosses trust zones and needs confirmation", s.endpointKey);
            return {};
        }
        case clipboard::PasteStatus::SuppressedSameOrigin:
            (*result)["accepted"] = "false";
            return {};
        case clipboard::PasteStatus::Denied:
            audit(storage::AuditEventType::ClipboardCrossZone, "clipboard.denied", s.endpointKey, s.key,
                  {{"source_zone", clipboard::toString(out->origin.zone)}, {"target_zone", clipboard::toString(target.zone)}});
            return fail(ErrorCode::PermissionDenied, "clipboard transfer denied by trust-zone policy: " + out->decision.reason);
        case clipboard::PasteStatus::ContentNotFetched:
            return fail(ErrorCode::Unavailable, "clipboard content has not been fetched from its origin yet");
        default:
            return fail(ErrorCode::Unsupported, "clipboard format not supported");
    }
}

Status Core::clipboardPaste(const Args& args, ResultMap* result) {
    if (shieldActive()) return fail(ErrorCode::Locked, "shield is active");
    auto* s = sessionByKey(focused_);
    if (!s || !session::isConnected(s->sm.state())) return fail(ErrorCode::Unavailable, "no connected focused endpoint");
    auto cur = broker_.current();
    if (!cur) return fail(ErrorCode::NotFound, "clipboard broker holds no item");
    clipboard::EntryId entry = cur->id;
    if (auto eit = args.find("entry"); eit != args.end() && !eit->second.empty()) entry = std::strtoull(eit->second.c_str(), nullptr, 10);
    auto cit = args.find("confirm");
    return pasteToSession(*s, entry, cit != args.end() && cit->second == "true", result);
}

// The shell's answer to a ClipboardConfirmationRequested event.
Status Core::clipboardConfirm(const Args& args, ResultMap* result) {
    if (shieldActive()) return fail(ErrorCode::Locked, "shield is active");
    auto rit = args.find("request");
    const std::uint64_t id = rit == args.end() ? 0 : std::strtoull(rit->second.c_str(), nullptr, 10);
    auto it = confirms_.find(id);
    if (it == confirms_.end() || it->second.deadlineMs < uptime_.elapsed()) {
        if (it != confirms_.end()) confirms_.erase(it);
        return fail(ErrorCode::NotFound, "no such pending clipboard confirmation (expired or already answered)");
    }
    const PendingConfirm pending = it->second;
    confirms_.erase(it);
    auto ait = args.find("allow");
    const bool allow = ait != args.end() && (ait->second == "true" || ait->second == "1");
    if (!allow) {
        count("clipboard_confirmations_denied");
        audit(storage::AuditEventType::ClipboardCrossZone, "clipboard.declined_by_user", {}, pending.targetSession);
        (*result)["status"] = "declined";
        (*result)["accepted"] = "false";
        return {};
    }
    count("clipboard_confirmations_allowed");
    if (pending.targetSession.empty()) {
        // Controller-local target: the shell fetches with ClipboardRequest{confirmed=true}.
        (*result)["status"] = "confirmed";
        (*result)["target"] = "controller";
        return {};
    }
    auto* s = sessionByKey(pending.targetSession);
    if (!s || !session::isConnected(s->sm.state())) return fail(ErrorCode::Unavailable, "target session is no longer connected");
    return pasteToSession(*s, pending.entry, true, result);
}

void Core::clipboardClear() {
    broker_.clearAll(clipboard::Clock::now());
    offers_.clear();
    deliveries_.clear();
    confirms_.clear();
    count("clipboard_clears");
}

// ---------------- controller-local clipboard bridge (shell <-> broker) ----------------

// The shell reports that the controller's own clipboard changed. Core fetches the text
// lazily from that client; it is only ever sent to a remote by an explicit paste.
void Core::controllerClipboardOffer(ClientState& c, std::uint64_t requestId, const v1::ClipboardOffer& offer) {
    if (shieldActive()) return sendError(c, requestId, Error{ErrorCode::Locked, "shield is active"});
    if (offer.formats_size() > 16 || offer.offer_id().empty() || offer.offer_id().size() > 64)
        return sendError(c, requestId, Error{ErrorCode::InvalidArgument, "offer needs an offer_id (<= 64 bytes) and at most 16 formats"});
    clipboard::OfferAnnouncement ann;  // nil endpoint / session = the controller itself
    ann.zone = controllerZone_;
    ann.sizeBytes = offer.total_size_bytes();
    ann.sensitive = offer.sensitive();
    ann.formats = formatsOf(offer);
    const auto r = broker_.announceOffer(ann, clipboard::Clock::now());
    count(std::string("controller_clipboard_offer_") + clipboard::toString(r.disposition));
    if (r.disposition == clipboard::OfferDisposition::RejectedTooLarge)
        return sendError(c, requestId, Error{ErrorCode::ResourceExhausted, "clipboard item exceeds the size limit"});
    if (r.disposition == clipboard::OfferDisposition::Accepted || r.disposition == clipboard::OfferDisposition::AcceptedNoText) {
        offers_[r.entry] = OfferRef{r.entry, {}, offer.offer_id(), c.serial};
        while (offers_.size() > 64) offers_.erase(offers_.begin());
        if (r.needsContentFetch) {
            v1::CoreToClient out;
            auto* ev = out.mutable_event();
            ev->set_sequence(++eventSeq_);
            ev->set_monotonic_time_ns(static_cast<std::uint64_t>(uptime_.nsecsElapsed()));
            ev->mutable_clipboard_request()->set_offer_id(offer.offer_id());
            ev->mutable_clipboard_request()->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
            ev->mutable_clipboard_request()->set_max_bytes(broker_.config().policy.maxTextBytes);
            (void)c.conn->send(out);  // only the offering client is asked
        }
        v1::StateEvent ev;
        auto* o = ev.mutable_clipboard_offer();
        o->set_offer_id(entryBytes(r.entry));
        *o->mutable_formats() = offer.formats();
        o->set_trust_zone(protoZone(controllerZone_));
        o->set_trust_zone_name("controller");
        o->set_total_size_bytes(offer.total_size_bytes());
        o->set_sensitive(offer.sensitive());
        broadcast(std::move(ev));
    }
    sendOk(c, requestId);
}

void Core::controllerClipboardData(ClientState& c, std::uint64_t requestId, const v1::ClipboardData& data) {
    auto wipe = [&] {
        auto& d = const_cast<std::string&>(data.data());
        vault::secureZero(d.data(), d.size());
    };
    if (shieldActive()) {
        wipe();
        return sendError(c, requestId, Error{ErrorCode::Locked, "shield is active"});
    }
    for (auto& [entry, ref] : offers_) {
        if (!ref.sessionKey.empty() || ref.clientSerial != c.serial || ref.workerOfferId != data.offer_id()) continue;
        if (data.error().code() != v1::ERROR_CODE_OK) {
            offers_.erase(entry);
            return sendOk(c, requestId);
        }
        auto r = broker_.provideContent(entry, data.data(), clipboard::Clock::now());
        wipe();
        if (r && *r == clipboard::OfferDisposition::SuppressedEcho) count("clipboard_offer_suppressed_echo");
        else count(r ? "controller_clipboard_content_fetched" : "clipboard_content_rejected");
        const bool keep = r && *r == clipboard::OfferDisposition::Accepted;
        if (!keep) offers_.erase(entry);
        if (!r) return sendError(c, requestId, r.error());
        return sendOk(c, requestId);
    }
    wipe();
    sendError(c, requestId, Error{ErrorCode::NotFound, "no controller clipboard offer is waiting for this data"});
}

// The shell wants a broker item for the controller's own clipboard (remote -> controller).
void Core::controllerClipboardRequest(ClientState& c, std::uint64_t requestId, const v1::ClipboardRequest& req) {
    if (shieldActive()) return sendError(c, requestId, Error{ErrorCode::Locked, "shield is active"});
    if (req.format() != v1::CLIPBOARD_FORMAT_UNSPECIFIED && req.format() != v1::CLIPBOARD_FORMAT_TEXT_UTF8)
        return sendError(c, requestId, Error{ErrorCode::Unsupported, "only text can be transferred"});
    clipboard::EntryId entry = entryFromBytes(req.offer_id());
    if (entry == 0) {
        auto cur = broker_.current();
        if (!cur) return sendError(c, requestId, Error{ErrorCode::NotFound, "clipboard broker holds no item"});
        entry = cur->id;
    }
    clipboard::PasteTarget target;  // nil endpoint / session = controller
    target.zone = controllerZone_;
    auto out = broker_.requestPaste(entry, target, req.confirmed(), clipboard::Clock::now());
    if (!out) return sendError(c, requestId, out.error());
    count(std::string("controller_clipboard_paste_") + clipboard::toString(out->status));
    switch (out->status) {
        case clipboard::PasteStatus::Delivered: {
            if (req.max_bytes() != 0 && out->text.size() > req.max_bytes())
                return sendError(c, requestId, Error{ErrorCode::ResourceExhausted, "clipboard item is larger than max_bytes"});
            if (out->decision.crossesZones)
                audit(storage::AuditEventType::ClipboardCrossZone, "clipboard.crossed_zone", {}, {},
                      {{"source_zone", clipboard::toString(out->origin.zone)},
                       {"target_zone", clipboard::toString(target.zone)},
                       {"target", "controller"},
                       {"format", "text"},
                       {"byte_count", std::to_string(out->text.size())},
                       {"confirmed", req.confirmed() ? "true" : "false"}});
            v1::Response r;
            r.set_request_id(requestId);
            auto* d = r.mutable_clipboard_data();
            d->set_offer_id(entryBytes(entry));
            d->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
            d->set_data(std::string(out->text.view()));
            v1::CoreToClient msg;
            *msg.mutable_response() = std::move(r);
            (void)c.conn->send(msg);
            auto* sent = msg.mutable_response()->mutable_clipboard_data()->mutable_data();
            vault::secureZero(sent->data(), sent->size());
            return;
        }
        case clipboard::PasteStatus::NeedsConfirmation: {
            const auto id = askClipboardConfirmation(*out, entry, {}, {}, target.zone);
            return sendError(c, requestId,
                             Error{ErrorCode::PermissionDenied, "needs_confirmation: request " + std::to_string(id) +
                                                                    "; resend with confirmed=true after the user approved"});
        }
        case clipboard::PasteStatus::SuppressedSameOrigin:
            return sendError(c, requestId, Error{ErrorCode::AlreadyExists, "the controller clipboard is the origin of this item"});
        case clipboard::PasteStatus::Denied:
            return sendError(c, requestId, Error{ErrorCode::PermissionDenied,
                                                 "clipboard transfer denied by trust-zone policy: " + out->decision.reason});
        case clipboard::PasteStatus::ContentNotFetched:
            return sendError(c, requestId, Error{ErrorCode::Unavailable, "clipboard content has not been fetched from its origin yet"});
        default:
            return sendError(c, requestId, Error{ErrorCode::Unsupported, "clipboard format not supported"});
    }
}

}  // namespace rws::core
