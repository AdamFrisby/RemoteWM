// Clipboard brokerage (design §16, CLIP-001..006). The broker (libs/clipboard) owns every
// decision; core moves offers and text between workers, the shell's controller-local
// clipboard and the broker. Nothing is ever broadcast: text reaches a target only through an
// explicit paste that passes the trust-zone matrix. Contents are never logged or audited.
#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/vault/secure_buffer.h"

namespace remotewm::core {

namespace {
std::string entryBytes(clipboard::EntryId entry) {
    std::string id(16, '\0');
    for (int i = 0; i < 8; ++i)
        id[static_cast<std::size_t>(i)] = static_cast<char>((entry >> (8 * i)) & 0xff);
    return id;
}
clipboard::EntryId entryFromBytes(const std::string& id) {
    if (id.size() != 16)
        return 0;
    clipboard::EntryId e = 0;
    for (int i = 0; i < 8; ++i)
        e |= static_cast<clipboard::EntryId>(static_cast<unsigned char>(id[static_cast<std::size_t>(i)])) << (8 * i);
    return e;
}
v1::TrustZone protoZone(clipboard::TrustZone z) {
    switch (z) {
        case clipboard::TrustZone::Personal:
            return v1::TRUST_ZONE_PERSONAL;
        case clipboard::TrustZone::Work:
            return v1::TRUST_ZONE_WORK;
        case clipboard::TrustZone::Production:
            return v1::TRUST_ZONE_RESTRICTED;
        case clipboard::TrustZone::Lab:
            return v1::TRUST_ZONE_CUSTOM;
        default:
            return v1::TRUST_ZONE_UNTRUSTED;
    }
}
std::vector<clipboard::ClipboardFormat> formatsOf(const v1::ClipboardOffer& offer) {
    std::vector<clipboard::ClipboardFormat> out;
    for (const auto& f : offer.formats()) {
        switch (f.format()) {
            case v1::CLIPBOARD_FORMAT_TEXT_UTF8:
                out.push_back(clipboard::ClipboardFormat::PlainText);
                break;
            case v1::CLIPBOARD_FORMAT_HTML:
                out.push_back(clipboard::ClipboardFormat::Html);
                break;
            case v1::CLIPBOARD_FORMAT_IMAGE_PNG:
                out.push_back(clipboard::ClipboardFormat::Image);
                break;
            case v1::CLIPBOARD_FORMAT_FILE_LIST:
                out.push_back(clipboard::ClipboardFormat::FileList);
                break;
            default:
                out.push_back(clipboard::ClipboardFormat::Other);
                break;
        }
    }
    return out;
}
}  // namespace

clipboard::TrustZone Core::zoneOf(const std::string& endpointKey) const {
    auto it = endpoints_.find(endpointKey);
    if (it == endpoints_.end())
        return clipboard::TrustZone::Untrusted;
    switch (it->second.trust_zone()) {
        case v1::TRUST_ZONE_PERSONAL:
            return clipboard::TrustZone::Personal;
        case v1::TRUST_ZONE_WORK:
            return clipboard::TrustZone::Work;
        case v1::TRUST_ZONE_RESTRICTED:
            return clipboard::TrustZone::Production;
        case v1::TRUST_ZONE_CUSTOM:
            return clipboard::TrustZone::Lab;
        default:
            return clipboard::TrustZone::Untrusted;
    }
}

// ---------------- remote (worker) side ----------------

void Core::onWorkerClipboardOffer(SessionRt& s, const v1::ClipboardOffer& offer) {
    if (shieldActive() || offer.formats_size() > 16 || offer.offer_id().size() > 64)
        return;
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
    OfferRef ref{r.entry, s.key, offer.offer_id(), 0};
    // Lazy offers (size unknown, e.g. RDP cliprdr): nothing is pulled from the remote until an
    // explicit paste asks for it (§16.5). Offers that state their size are fetched right away.
    ref.lazy = offer.total_size_bytes() == 0;
    ref.hasText = false;
    for (const auto& f : offer.formats()) {
        if (f.format() == v1::CLIPBOARD_FORMAT_TEXT_UTF8)
            ref.hasText = true;
        else if (f.format() == v1::CLIPBOARD_FORMAT_HTML || f.format() == v1::CLIPBOARD_FORMAT_IMAGE_PNG)
            ref.richFormats.insert(f.format());
        if (f.size_bytes() != 0)
            ref.lazy = false;
    }
    if (ref.lazy)
        count("clipboard_offers_lazy");
    const bool fetchNow = r.needsContentFetch && !ref.lazy;
    offers_[r.entry] = std::move(ref);
    while (offers_.size() > 64)
        offers_.erase(offers_.begin());
    if (fetchNow) {
        v1::CoreToWorker m;
        auto* q = m.mutable_clipboard_request();
        q->set_offer_id(offer.offer_id());
        q->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
        q->set_max_bytes(broker_.config().policy.maxTextBytes);
        sendClipboard(s, m);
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
    // Rich contents go only to the requesting client. Keep the history metadata-only.
    if (data.format() == v1::CLIPBOARD_FORMAT_HTML || data.format() == v1::CLIPBOARD_FORMAT_IMAGE_PNG) {
        for (auto it = pendingControllerPastes_.begin(); it != pendingControllerPastes_.end(); ++it) {
            const auto ref = offers_.find(it->first);
            if (ref == offers_.end() || ref->second.sessionKey != s.key ||
                ref->second.workerOfferId != data.offer_id() || it->second.req.format() != data.format())
                continue;
            const auto pending = it->second;
            pendingControllerPastes_.erase(it);
            auto* client = clientBySerial(pending.clientSerial);
            if (!client)
                break;
            if (shieldActive() || !liveRichOffer(ref->first, controllerZone_) ||
                zoneOf(s.endpointKey) != controllerZone_ || !zoneAllowsRichClipboard(s.endpointKey) ||
                data.error().code() != v1::ERROR_CODE_OK || data.data().empty() || data.data().size() > (1u << 20) ||
                (pending.req.max_bytes() && data.data().size() > pending.req.max_bytes())) {
                sendError(*client, pending.requestId,
                          Error{ErrorCode::Unavailable, "rich clipboard item unavailable or too large"});
                break;
            }
            v1::CoreToClient out;
            auto* response = out.mutable_response();
            response->set_request_id(pending.requestId);
            auto* item = response->mutable_clipboard_data();
            item->set_offer_id(pending.req.offer_id());
            item->set_format(data.format());
            item->set_data(data.data());
            (void)client->conn->sendSensitive(out);
            vault::secureZero(item->mutable_data()->data(), item->data().size());
            break;
        }
    }
    // A rich format fetched from the origin on behalf of a target's request: relay it, never keep it.
    for (auto it = richFetches_.begin(); it != richFetches_.end(); ++it) {
        if (it->originSession != s.key || it->originOfferId != data.offer_id() ||
            it->format != static_cast<int>(data.format()))
            continue;
        const RichFetch fetch = *it;
        richFetches_.erase(it);
        auto* target = sessionByKey(fetch.targetSession);
        auto dit = deliveries_.find(fetch.deliveryId);
        if (!target || dit == deliveries_.end() || dit->second.targetSession != fetch.targetSession)
            return;
        v1::CoreToWorker m;
        auto* d = m.mutable_clipboard_data();
        d->set_offer_id(fetch.deliveryId);
        d->set_format(data.format());
        const bool tooLarge = data.data().size() > (std::size_t{8} << 20);
        if (data.error().code() != v1::ERROR_CODE_OK || shieldActive() || tooLarge) {
            d->mutable_error()->set_code(tooLarge ? v1::ERROR_CODE_RESOURCE_EXHAUSTED : v1::ERROR_CODE_UNAVAILABLE);
            d->mutable_error()->set_message("rich clipboard content is not available");
            sendClipboard(*target, m);
            count("clipboard_rich_failures");
            return;
        }
        d->set_data(data.data());
        sendClipboard(*target, m, true);  // clipboard content: frame buffer wiped after the write
        vault::secureZero(d->mutable_data()->data(), d->data().size());
        count("clipboard_rich_deliveries");
        return;
    }
    if (data.format() != v1::CLIPBOARD_FORMAT_TEXT_UTF8 && data.format() != v1::CLIPBOARD_FORMAT_UNSPECIFIED)
        return;
    for (auto& [entry, ref] : offers_) {
        if (ref.sessionKey != s.key || ref.workerOfferId != data.offer_id())
            continue;
        const clipboard::EntryId id = entry;
        auto pending = pendingPastes_.find(id);
        // A controller paste waiting for this text (remote -> this computer).
        std::optional<PendingControllerPaste> controllerPaste;
        if (auto cp = pendingControllerPastes_.find(id);
            cp != pendingControllerPastes_.end() && (cp->second.req.format() == v1::CLIPBOARD_FORMAT_TEXT_UTF8 ||
                                                     cp->second.req.format() == v1::CLIPBOARD_FORMAT_UNSPECIFIED)) {
            controllerPaste = cp->second;
            pendingControllerPastes_.erase(cp);
        }
        const auto answerController = [&] {
            if (!controllerPaste)
                return;
            auto* client = clientBySerial(controllerPaste->clientSerial);
            if (!client)
                return;
            if (data.error().code() != v1::ERROR_CODE_OK || !offers_.count(id))
                return sendError(*client, controllerPaste->requestId,
                                 Error{ErrorCode::Unavailable, "the origin did not provide the clipboard content"});
            controllerClipboardRequest(*client, controllerPaste->requestId, controllerPaste->req);
        };
        if (data.error().code() != v1::ERROR_CODE_OK) {
            answerController();
            if (pending != pendingPastes_.end()) {
                pendingPastes_.erase(pending);
                notify("warning", "Clipboard paste failed: the origin no longer provides the content", s.endpointKey);
            }
            return;
        }
        auto r = broker_.provideContent(id, data.data(), clipboard::Clock::now());
        // The fetched text may reveal the offer to be our own delivery coming back (§16.4).
        if (r && *r == clipboard::OfferDisposition::SuppressedEcho)
            count("clipboard_offer_suppressed_echo");
        else
            count(r ? "clipboard_content_fetched" : "clipboard_content_rejected");
        const bool kept = r && *r == clipboard::OfferDisposition::Accepted;
        if (!kept)
            offers_.erase(id);
        answerController();
        if (pending == pendingPastes_.end())
            return;
        // The paste that triggered this lazy fetch continues now that the broker holds the text.
        const PendingPaste paste = pending->second;
        pendingPastes_.erase(pending);
        auto* target = sessionByKey(paste.targetSession);
        if (!kept || !target || !session::isConnected(target->sm.state()) || shieldActive())
            return;
        google::protobuf::Map<std::string, std::string> result;
        if (auto st = pasteToSession(*target, id, paste.confirmed, &result); !st)
            notify("warning", "Clipboard paste was not delivered: " + st.error().message, target->endpointKey);
        return;
    }
}

void Core::onWorkerClipboardRequest(SessionRt& s, const v1::ClipboardRequest& req) {
    v1::CoreToWorker m;
    auto* d = m.mutable_clipboard_data();
    d->set_offer_id(req.offer_id());
    d->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    d->set_format(req.format());
    auto it = deliveries_.find(req.offer_id());
    auto refuse = [&](v1::ErrorCode code, const char* why) {
        d->mutable_error()->set_code(code);
        d->mutable_error()->set_message(why);
        sendClipboard(s, m);
    };
    if (it == deliveries_.end() || it->second.targetSession != s.key || shieldActive())
        return refuse(v1::ERROR_CODE_NOT_FOUND, "no clipboard delivery pending for this session");
    Delivery& del = it->second;
    const bool localRich = !del.hasText && del.originSession.empty() && del.richFormats.contains(req.format());
    if (localRich && (zoneOf(s.endpointKey) != controllerZone_ || !zoneAllowsRichClipboard(s.endpointKey) ||
                      (req.max_bytes() && del.text.size() > req.max_bytes())))
        return refuse(v1::ERROR_CODE_PERMISSION_DENIED, "clipboard destination or size limit changed");
    if (localRich || (req.format() == v1::CLIPBOARD_FORMAT_TEXT_UTF8 && del.hasText)) {
        d->set_data(std::string(del.text.view()));
        sendClipboard(s, m, true);  // clipboard content: frame buffer wiped after the write
        vault::secureZero(d->mutable_data()->data(), d->data().size());
        if (localRich)
            del.text.wipe();
        if ((localRich || del.richFormats.empty()) && !s.desktopChannel)
            deliveries_.erase(it);  // rich formats of the same paste may still be asked for
        count("clipboard_deliveries");
        return;
    }
    // Rich formats were offered to this target only if the paste was allowed to carry them
    // (same trust zone, both zones permit rich content). Fetched from the origin on demand.
    if (!del.richFormats.count(static_cast<int>(req.format())))
        return refuse(v1::ERROR_CODE_PERMISSION_DENIED, "this clipboard format is not part of the delivery");
    auto* origin = sessionByKey(del.originSession);
    if (!origin || !session::isConnected(origin->sm.state()))
        return refuse(v1::ERROR_CODE_UNAVAILABLE, "the origin of this clipboard item is gone");
    v1::CoreToWorker q;
    q.mutable_clipboard_request()->set_offer_id(del.originOfferId);
    q.mutable_clipboard_request()->set_format(req.format());
    q.mutable_clipboard_request()->set_max_bytes(
        req.max_bytes() != 0 ? std::min<std::uint64_t>(req.max_bytes(), 8u << 20) : (8u << 20));
    if (!sendClipboard(*origin, q))
        return refuse(v1::ERROR_CODE_UNAVAILABLE, "the origin of this clipboard item is gone");
    std::erase_if(richFetches_, [&](const RichFetch& f) {
        return f.targetSession == s.key && f.format == static_cast<int>(req.format());
    });
    while (richFetches_.size() >= 16)
        richFetches_.erase(richFetches_.begin());
    richFetches_.push_back(
        RichFetch{del.originSession, del.originOfferId, static_cast<int>(req.format()), s.key, req.offer_id()});
    count("clipboard_rich_requests");
}

// ---------------- explicit paste ----------------

std::uint64_t Core::askClipboardConfirmation(const clipboard::PasteOutcome& out, clipboard::EntryId entry,
                                             const std::string& targetSessionKey, const std::string& targetEndpointKey,
                                             clipboard::TrustZone targetZone) {
    const qint64 now = uptime_.elapsed();
    std::erase_if(confirms_, [&](const auto& kv) { return kv.second.deadlineMs < now; });
    while (confirms_.size() >= 16)
        confirms_.erase(confirms_.begin());
    const std::uint64_t id = ++confirmSeq_;
    confirms_[id] = PendingConfirm{entry, targetSessionKey, now + options_.clipboardConfirmTimeoutMs};
    count("clipboard_confirmations_requested");
    v1::StateEvent ev;
    auto* c = ev.mutable_clipboard_confirmation();
    c->set_request_id(id);
    c->set_target_session_id(targetSessionKey);
    c->set_target_endpoint_id(targetEndpointKey);
    if (!out.origin.endpoint.isNil())
        c->set_origin_endpoint_id(out.origin.endpoint.value.toBytes());
    c->set_origin_zone(clipboard::toString(out.origin.zone));
    c->set_target_zone(clipboard::toString(targetZone));
    c->set_size_bytes(out.origin.sizeBytes);
    c->set_reason(out.decision.reason);
    c->set_expires_in_ms(static_cast<std::uint32_t>(options_.clipboardConfirmTimeoutMs));
    broadcast(std::move(ev));
    return id;
}

Status Core::pasteToSession(SessionRt& s, clipboard::EntryId entry, bool confirmed, ResultMap* result,
                            const v1::ClipboardData* localRich) {
    // The worker drops what its clipboard channel may not carry (direction off / from-remote only): refuse here,
    // with the reason, instead of counting a delivery that never happens (Linux VM finding 4).
    {
        v1::ClipboardPolicy policy = s.profile.clipboard_policy();
        applyZoneClipboardPolicy(s, &policy);
        const bool toRemote = policy.direction() == v1::CLIPBOARD_DIRECTION_TO_REMOTE ||
                              policy.direction() == v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL;
        if ((!s.desktopChannel && (s.agentOnly || !s.worker)) || !toRemote) {
            count("clipboard_paste_refused_channel_off");
            (*result)["status"] = "refused";
            (*result)["accepted"] = "false";
            return fail(
                ErrorCode::Unsupported,
                !s.desktopChannel && (s.agentOnly || !s.worker)
                    ? "No clipboard channel. Connect a clipboard-capable Host."
                : policy.direction() == v1::CLIPBOARD_DIRECTION_FROM_REMOTE
                    ? "the clipboard of this endpoint only copies from it (setting from-remote): pastes into it are off"
                    : "the clipboard of this endpoint is off: pastes into it are not delivered (the endpoint's "
                      "clipboard "
                      "setting must be to-remote or both)");
        }
    }
    if (s.desktopChannel && !(s.desktopAllowed & 1))
        return fail(ErrorCode::PermissionDenied, "Enable Share new clipboard items in the Host tray while connected.");
    clipboard::PasteTarget target{persist::idFromBytes<EndpointId>(s.endpointKey), s.id, zoneOf(s.endpointKey)};
    // Rich formats (HTML, images) of a remote offer travel only within one trust zone, and only
    // between zones that allow rich content at all; text follows the trust matrix as always.
    std::set<int> rich;
    std::string originSession, originOfferId;
    bool originHasText = true;
    if (auto oit = offers_.find(entry);
        oit != offers_.end() && !oit->second.sessionKey.empty() && oit->second.sessionKey != s.key) {
        const auto* origin = sessionByKey(oit->second.sessionKey);
        originHasText = oit->second.hasText;
        if (origin && session::isConnected(origin->sm.state()) && zoneOf(origin->endpointKey) == target.zone &&
            zoneAllowsRichClipboard(origin->endpointKey) && zoneAllowsRichClipboard(s.endpointKey)) {
            rich = oit->second.richFormats;
            originSession = oit->second.sessionKey;
            originOfferId = oit->second.workerOfferId;
        }
        if (!originHasText && rich.empty())
            return fail(ErrorCode::PermissionDenied,
                        oit->second.richFormats.empty()
                            ? "this clipboard item has no transferable format"
                            : "rich clipboard formats do not cross trust zones (text only)");
    }
    auto offerTarget = [&](clipboard::SecureText text, bool hasText) -> Status {
        auto id = ipc::generateToken(16);
        if (!id)
            return std::unexpected(id.error());
        v1::CoreToWorker m;
        auto* o = m.mutable_offer_clipboard();
        o->set_offer_id(*id);
        if (auto* origin = sessionByKey(originSession))
            o->set_origin_endpoint_id(origin->endpointKey);
        if (hasText) {
            auto* f = o->add_formats();
            f->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
            f->set_size_bytes(text.size());
            o->set_total_size_bytes(text.size());
        }
        for (int fmt : rich)
            o->add_formats()->set_format(static_cast<v1::ClipboardFormat>(fmt));  // size unknown: lazy
        deliveries_.clear();                                                      // one pending delivery at a time
        richFetches_.clear();
        deliveries_[*id] = Delivery{std::move(text), s.key, hasText, originSession, originOfferId, rich};
        if (!sendClipboard(s, m))
            return fail(ErrorCode::Unavailable, "worker not reachable");
        if (!rich.empty()) {
            count("clipboard_rich_offers");
            (*result)["rich_formats"] = std::to_string(rich.size());
        }
        return {};
    };
    if (localRich) {
        if (controllerZone_ != target.zone || !zoneAllowsRichClipboard(s.endpointKey) ||
            !liveRichOffer(entry, target.zone))
            return fail(ErrorCode::PermissionDenied, "Rich clipboard requires a current item in the same trust zone.");
        rich.insert(localRich->format());
        return offerTarget(clipboard::SecureText(localRich->data()), false);
    }
    if (!originHasText) {  // e.g. an image copied remotely: nothing for the text broker to decide
        (*result)["status"] = "delivered";
        (*result)["target_zone"] = clipboard::toString(target.zone);
        count("clipboard_paste_rich_only");
        return offerTarget(clipboard::SecureText{}, false);
    }
    auto out = broker_.requestPaste(entry, target, confirmed, clipboard::Clock::now());
    if (!out)
        return std::unexpected(out.error());
    (*result)["status"] = clipboard::toString(out->status);
    (*result)["origin_zone"] = clipboard::toString(out->origin.zone);
    (*result)["target_zone"] = clipboard::toString(target.zone);
    count(std::string("clipboard_paste_") + clipboard::toString(out->status));
    switch (out->status) {
        case clipboard::PasteStatus::Delivered: {
            const std::uint64_t size = out->text.size();
            if (auto st = offerTarget(std::move(out->text), true); !st)
                return st;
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
            (*result)["status"] =
                "needs_confirmation";  // answer with clipboard.confirm (or re-invoke with confirm=true)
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
                  {{"source_zone", clipboard::toString(out->origin.zone)},
                   {"target_zone", clipboard::toString(target.zone)}});
            return fail(ErrorCode::PermissionDenied,
                        "clipboard transfer denied by trust-zone policy: " + out->decision.reason);
        case clipboard::PasteStatus::ContentNotFetched: {
            // Lazy origin: ask it for the text now; the paste continues when the data arrives.
            auto oit = offers_.find(entry);
            auto* origin = oit == offers_.end() ? nullptr : sessionByKey(oit->second.sessionKey);
            if (!origin || !oit->second.lazy || !session::isConnected(origin->sm.state()))
                return fail(ErrorCode::Unavailable, "clipboard content has not been fetched from its origin yet");
            v1::CoreToWorker q;
            q.mutable_clipboard_request()->set_offer_id(oit->second.workerOfferId);
            q.mutable_clipboard_request()->set_format(v1::CLIPBOARD_FORMAT_TEXT_UTF8);
            q.mutable_clipboard_request()->set_max_bytes(broker_.config().policy.maxTextBytes);
            if (!sendClipboard(*origin, q))
                return fail(ErrorCode::Unavailable, "the origin of this clipboard item is gone");
            while (pendingPastes_.size() >= 8)
                pendingPastes_.erase(pendingPastes_.begin());
            pendingPastes_[entry] = PendingPaste{s.key, confirmed};
            count("clipboard_lazy_fetches");
            (*result)["status"] = "fetching";  // delivered (or refused, with a notification) once the origin answered
            return {};
        }
        default:
            return fail(ErrorCode::Unsupported, "clipboard format not supported");
    }
}

Status Core::clipboardPaste(const Args& args, ResultMap* result) {
    if (shieldActive())
        return fail(ErrorCode::Locked, "shield is active");
    auto* s = sessionByKey(focused_);
    if (!s || !session::isConnected(s->sm.state()))
        return fail(ErrorCode::Unavailable, "no connected focused endpoint");
    auto cur = broker_.current();
    if (!cur)
        return fail(ErrorCode::NotFound, "clipboard broker holds no item");
    clipboard::EntryId entry = cur->id;
    if (auto eit = args.find("entry"); eit != args.end() && !eit->second.empty())
        entry = std::strtoull(eit->second.c_str(), nullptr, 10);
    auto cit = args.find("confirm");
    const auto shortcut = args.find("window");
    std::uint64_t window = 0;
    if (shortcut != args.end()) {
        const auto origin = offers_.find(entry);
        const auto expected = args.find("session");
        window = std::strtoull(shortcut->second.c_str(), nullptr, 10);
        if (!s->desktopChannel || !window || !s->windows.contains(window) || expected == args.end() ||
            expected->second != s->id.toString() || !inputEligible(*s) || origin == offers_.end() ||
            !origin->second.sessionKey.empty() || !args.contains("local_offer") ||
            QByteArray::fromStdString(origin->second.workerOfferId).toHex().toStdString() != args.at("local_offer"))
            return fail(ErrorCode::Unavailable, "The active window or clipboard changed. Paste again.");
    }
    s->pasteToken.clear();
    auto st = pasteToSession(*s, entry, cit != args.end() && cit->second == "true", result);
    if (st && window && result->contains("status") && result->at("status") == "delivered" && deliveries_.size() == 1 &&
        deliveries_.begin()->second.targetSession == s->key) {
        s->pasteWindow = window;
        s->pasteToken = deliveries_.begin()->first;
        s->pasteDeadline = uptime_.elapsed() + 1200;
    }
    return st;
}

// The shell's answer to a ClipboardConfirmationRequested event.
Status Core::clipboardConfirm(const Args& args, ResultMap* result) {
    if (shieldActive())
        return fail(ErrorCode::Locked, "shield is active");
    auto rit = args.find("request");
    const std::uint64_t id = rit == args.end() ? 0 : std::strtoull(rit->second.c_str(), nullptr, 10);
    auto it = confirms_.find(id);
    if (it == confirms_.end() || it->second.deadlineMs < uptime_.elapsed()) {
        if (it != confirms_.end())
            confirms_.erase(it);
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
        (*result)["offer_id"] = QByteArray::fromStdString(entryBytes(pending.entry)).toHex().toStdString();
        return {};
    }
    auto* s = sessionByKey(pending.targetSession);
    if (!s || !session::isConnected(s->sm.state()))
        return fail(ErrorCode::Unavailable, "target session is no longer connected");
    return pasteToSession(*s, pending.entry, true, result);
}

void Core::clipboardClear() {
    broker_.clearAll(clipboard::Clock::now());
    offers_.clear();
    deliveries_.clear();
    confirms_.clear();
    pendingPastes_.clear();
    pendingControllerPastes_.clear();
    richFetches_.clear();
    count("clipboard_clears");
}

// ---------------- controller-local clipboard bridge (shell <-> broker) ----------------

// The shell reports that the controller's own clipboard changed. Core fetches the text
// lazily from that client; it is only ever sent to a remote by an explicit paste.
void Core::controllerClipboardOffer(ClientState& c, std::uint64_t requestId, const v1::ClipboardOffer& offer) {
    if (shieldActive())
        return sendError(c, requestId, Error{ErrorCode::Locked, "shield is active"});
    if (offer.formats_size() > 16 || offer.offer_id().empty() || offer.offer_id().size() > 64)
        return sendError(
            c, requestId,
            Error{ErrorCode::InvalidArgument, "offer needs an offer_id (<= 64 bytes) and at most 16 formats"});
    clipboard::OfferAnnouncement ann;  // nil endpoint / session = the controller itself
    ann.zone = controllerZone_;
    ann.sizeBytes = offer.total_size_bytes();
    ann.sensitive = offer.sensitive();
    ann.formats = formatsOf(offer);
    const auto r = broker_.announceOffer(ann, clipboard::Clock::now());
    count(std::string("controller_clipboard_offer_") + clipboard::toString(r.disposition));
    if (r.disposition == clipboard::OfferDisposition::RejectedTooLarge)
        return sendError(c, requestId, Error{ErrorCode::ResourceExhausted, "clipboard item exceeds the size limit"});
    if (r.disposition == clipboard::OfferDisposition::Accepted ||
        r.disposition == clipboard::OfferDisposition::AcceptedNoText) {
        OfferRef ref{r.entry, {}, offer.offer_id(), c.serial};
        if (offer.formats_size() == 1 && (offer.formats(0).format() == v1::CLIPBOARD_FORMAT_IMAGE_PNG ||
                                          offer.formats(0).format() == v1::CLIPBOARD_FORMAT_HTML)) {
            ref.hasText = false;
            ref.richFormats.insert(offer.formats(0).format());
        }
        offers_[r.entry] = std::move(ref);
        while (offers_.size() > 64)
            offers_.erase(offers_.begin());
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
        if (!ref.sessionKey.empty() || ref.clientSerial != c.serial || ref.workerOfferId != data.offer_id())
            continue;
        if (!ref.richFormats.empty() || data.format() == v1::CLIPBOARD_FORMAT_HTML ||
            data.format() == v1::CLIPBOARD_FORMAT_IMAGE_PNG) {
            const auto cur = broker_.current();
            auto* s = sessionByKey(focused_);
            const auto window = data.paste_window_id();
            if (!cur || cur->id != entry || !ref.richFormats.contains(data.format()) || !s ||
                s->key != data.paste_session_id() || !inputEligible(*s) ||
                (window && (!s->desktopChannel || !s->windows.contains(window))) ||
                data.error().code() != v1::ERROR_CODE_OK || data.data().empty() || data.data().size() > (1u << 20)) {
                wipe();
                return sendError(c, requestId,
                                 Error{ErrorCode::Unavailable, "Clipboard or active window changed. Paste again."});
            }
            s->pasteToken.clear();
            ResultMap result;
            auto sent = pasteToSession(*s, entry, false, &result, &data);
            wipe();
            if (!sent)
                return sendError(c, requestId, sent.error());
            if (window && deliveries_.size() == 1 && deliveries_.begin()->second.targetSession == s->key) {
                s->pasteWindow = window;
                s->pasteToken = deliveries_.begin()->first;
                s->pasteDeadline = uptime_.elapsed() + 1200;
            }
            return sendOk(c, requestId);
        }
        if (data.error().code() != v1::ERROR_CODE_OK) {
            offers_.erase(entry);
            return sendOk(c, requestId);
        }
        auto r = broker_.provideContent(entry, data.data(), clipboard::Clock::now());
        wipe();
        if (r && *r == clipboard::OfferDisposition::SuppressedEcho)
            count("clipboard_offer_suppressed_echo");
        else
            count(r ? "controller_clipboard_content_fetched" : "clipboard_content_rejected");
        const bool keep = r && *r == clipboard::OfferDisposition::Accepted;
        if (!keep)
            offers_.erase(entry);
        if (!r)
            return sendError(c, requestId, r.error());
        return sendOk(c, requestId);
    }
    wipe();
    sendError(c, requestId, Error{ErrorCode::NotFound, "no controller clipboard offer is waiting for this data"});
}

// The shell wants a broker item for the controller's own clipboard (remote -> controller).
bool Core::liveRichOffer(clipboard::EntryId entry, clipboard::TrustZone zone) const {
    for (const auto& item : broker_.history())
        if (item.id == entry)
            return item.origin.zone == zone && !item.origin.sensitive && item.expiresAt > clipboard::Clock::now();
    return false;
}

void Core::fetchForController(ClientState& c, std::uint64_t requestId, const v1::ClipboardRequest& req,
                              clipboard::EntryId entry, SessionRt& origin, const std::string& offerId) {
    v1::CoreToWorker q;
    q.mutable_clipboard_request()->set_offer_id(offerId);
    const bool rich = req.format() == v1::CLIPBOARD_FORMAT_HTML || req.format() == v1::CLIPBOARD_FORMAT_IMAGE_PNG;
    q.mutable_clipboard_request()->set_format(rich ? req.format() : v1::CLIPBOARD_FORMAT_TEXT_UTF8);
    q.mutable_clipboard_request()->set_max_bytes(rich ? (1u << 20) : broker_.config().policy.maxTextBytes);
    if (!sendClipboard(origin, q))
        return sendError(c, requestId, Error{ErrorCode::Unavailable, "the origin of this clipboard item is gone"});
    if (auto old = pendingControllerPastes_.find(entry); old != pendingControllerPastes_.end())
        if (auto* oc = clientBySerial(old->second.clientSerial))
            sendError(*oc, old->second.requestId, Error{ErrorCode::Cancelled, "superseded by a newer request"});
    while (pendingControllerPastes_.size() >= 8)
        pendingControllerPastes_.erase(pendingControllerPastes_.begin());
    v1::ClipboardRequest again = req;
    again.set_offer_id(entryBytes(entry));
    pendingControllerPastes_[entry] = PendingControllerPaste{c.serial, requestId, again};
    count("clipboard_lazy_fetches_controller");
}

void Core::controllerClipboardRequest(ClientState& c, std::uint64_t requestId, const v1::ClipboardRequest& req) {
    if (shieldActive())
        return sendError(c, requestId, Error{ErrorCode::Locked, "shield is active"});
    const bool rich = req.format() == v1::CLIPBOARD_FORMAT_HTML || req.format() == v1::CLIPBOARD_FORMAT_IMAGE_PNG;
    if (!rich && req.format() != v1::CLIPBOARD_FORMAT_UNSPECIFIED && req.format() != v1::CLIPBOARD_FORMAT_TEXT_UTF8)
        return sendError(c, requestId, Error{ErrorCode::Unsupported, "unsupported clipboard format"});
    clipboard::EntryId entry = entryFromBytes(req.offer_id());
    if (entry == 0) {
        auto cur = broker_.current();
        if (!cur)
            return sendError(c, requestId, Error{ErrorCode::NotFound, "clipboard broker holds no item"});
        entry = cur->id;
    }
    if (rich) {
        const auto it = offers_.find(entry);
        auto* origin = it == offers_.end() ? nullptr : sessionByKey(it->second.sessionKey);
        if (!origin || !session::isConnected(origin->sm.state()) || !it->second.richFormats.contains(req.format()))
            return sendError(c, requestId, Error{ErrorCode::NotFound, "clipboard format is no longer available"});
        if (!liveRichOffer(entry, controllerZone_) || zoneOf(origin->endpointKey) != controllerZone_ ||
            !zoneAllowsRichClipboard(origin->endpointKey))
            return sendError(c, requestId,
                             Error{ErrorCode::PermissionDenied, "rich clipboard requires the same trust zone"});
        return fetchForController(c, requestId, req, entry, *origin, it->second.workerOfferId);
    }
    clipboard::PasteTarget target;  // nil endpoint / session = controller
    target.zone = controllerZone_;
    auto out = broker_.requestPaste(entry, target, req.confirmed(), clipboard::Clock::now());
    if (!out)
        return sendError(c, requestId, out.error());
    count(std::string("controller_clipboard_paste_") + clipboard::toString(out->status));
    switch (out->status) {
        case clipboard::PasteStatus::Delivered: {
            if (req.max_bytes() != 0 && out->text.size() > req.max_bytes())
                return sendError(c, requestId,
                                 Error{ErrorCode::ResourceExhausted, "clipboard item is larger than max_bytes"});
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
            (void)c.conn->sendSensitive(msg);
            auto* sent = msg.mutable_response()->mutable_clipboard_data()->mutable_data();
            vault::secureZero(sent->data(), sent->size());
            return;
        }
        case clipboard::PasteStatus::NeedsConfirmation: {
            const auto id = askClipboardConfirmation(*out, entry, {}, {}, target.zone);
            return sendError(
                c, requestId,
                Error{ErrorCode::PermissionDenied, "needs_confirmation: request " + std::to_string(id) +
                                                       "; resend with confirmed=true after the user approved"});
        }
        case clipboard::PasteStatus::SuppressedSameOrigin:
            return sendError(c, requestId,
                             Error{ErrorCode::AlreadyExists, "the controller clipboard is the origin of this item"});
        case clipboard::PasteStatus::Denied:
            return sendError(c, requestId,
                             Error{ErrorCode::PermissionDenied,
                                   "clipboard transfer denied by trust-zone policy: " + out->decision.reason});
        case clipboard::PasteStatus::ContentNotFetched: {
            // Lazy origin (RDP announces formats only): fetch the text now and answer this request when it arrives.
            auto oit = offers_.find(entry);
            auto* origin = oit == offers_.end() ? nullptr : sessionByKey(oit->second.sessionKey);
            if (!origin || !oit->second.lazy || !session::isConnected(origin->sm.state()))
                return sendError(
                    c, requestId,
                    Error{ErrorCode::Unavailable, "clipboard content has not been fetched from its origin yet"});
            fetchForController(c, requestId, req, entry, *origin, oit->second.workerOfferId);
            return;  // answered from onWorkerClipboardData
        }
        default:
            return sendError(c, requestId, Error{ErrorCode::Unsupported, "clipboard format not supported"});
    }
}

}  // namespace remotewm::core
