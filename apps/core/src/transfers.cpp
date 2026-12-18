// File drag and drop, core orchestration (ADR 0012 phase 2). See transfers.h for the model and
// apps/core/README.md "File drag and drop" for the client contract.
#include "transfers.h"

#include <QCoreApplication>
#include <QDir>
#include <QPointer>
#include <QStandardPaths>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/base/platform.h"
#include "remotewm/transfer/messages.h"
#include "remotewm/transfer/sanitize.h"

namespace remotewm::core {

namespace {
const char* kLog = "core.transfer";
constexpr qint64 kTickMs = 100;
constexpr qint64 kPublishIntervalMs = 200;
constexpr qint64 kCleanupIntervalMs = 10 * 60 * 1000;
constexpr qint64 kDragOutTimeoutMs = 6000;
constexpr qint64 kAgentGraceMs = 15000;    // an agent transfer survives a reconnect within this; then it fails
constexpr std::size_t kMaxLive = 64;       // transfers not yet finished
constexpr std::size_t kKeepFinished = 50;  // finished transfers kept for the tray / CLI
constexpr std::size_t kMaxPaths = 10000;
constexpr std::uint32_t kRdpReadBytes = 256u << 10;
constexpr std::size_t kMaxWindowsPathUnits = 259;  // FILEDESCRIPTORW.cFileName[260] incl. the terminator

std::string cleanText(const std::string& in, std::size_t max) {
    std::string out;
    for (unsigned char ch : in) {
        if (out.size() >= max)
            break;
        if (ch >= 0x20 && ch != 0x7f)
            out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::string humanBytes(std::uint64_t b) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(b);
    int u = 0;
    while (v >= 1000.0 && u < 4) {
        v /= 1000.0;
        ++u;
    }
    char buf[32];
    if (u == 0)
        std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(b));
    else
        std::snprintf(buf, sizeof buf, v < 10 ? "%.1f %s" : "%.0f %s", v, units[u]);
    return buf;
}

std::string countText(std::uint32_t files, std::uint32_t dirs) {
    std::string s = std::to_string(files) + (files == 1 ? " file" : " files");
    if (dirs)
        s += " in " + std::to_string(dirs) + (dirs == 1 ? " folder" : " folders");
    return s;
}

const char* directionName(v1::TransferDirection d) {
    switch (d) {
        case v1::TRANSFER_DIRECTION_TO_REMOTE:
            return "to_remote";
        case v1::TRANSFER_DIRECTION_FROM_REMOTE:
            return "from_remote";
        case v1::TRANSFER_DIRECTION_RELAY:
            return "relay";
        default:
            return "unspecified";
    }
}

const char* stateName(v1::TransferState s) {
    switch (s) {
        case v1::TRANSFER_STATE_AWAITING_CONFIRMATION:
            return "awaiting_confirmation";
        case v1::TRANSFER_STATE_SPECULATIVE:
            return "speculative";
        case v1::TRANSFER_STATE_PREPARING:
            return "preparing";
        case v1::TRANSFER_STATE_TRANSFERRING:
            return "transferring";
        case v1::TRANSFER_STATE_AVAILABLE:
            return "available";
        case v1::TRANSFER_STATE_COMPLETE:
            return "complete";
        case v1::TRANSFER_STATE_FAILED:
            return "failed";
        case v1::TRANSFER_STATE_CANCELLED:
            return "cancelled";
        case v1::TRANSFER_STATE_REFUSED:
            return "refused";
        case v1::TRANSFER_STATE_OFFERED:
            return "offered";
        default:
            return "unspecified";
    }
}

bool option(const v1::ConnectionProfile& p, const char* key, const char* value) {
    auto it = p.protocol_options().find(key);
    return it != p.protocol_options().end() && it->second == value;
}
std::string optionOr(const v1::ConnectionProfile& p, const char* key, std::string dflt) {
    auto it = p.protocol_options().find(key);
    return it == p.protocol_options().end() ? dflt : it->second;
}

// Human text for an agent / library reason token.
std::string reasonText(const std::string& token) {
    static const std::map<std::string, std::string> texts = {
        {"cancelled", "Cancelled"},
        {"disconnected", "The connection to the endpoint was lost"},
        {"hash_mismatch", "The received data did not verify"},
        {"source_changed", "A source file changed while it was being sent"},
        {"io_error", "A file could not be read or written"},
        {"limit_exceeded", "Too many files or too much data (transfer limits)"},
        {"no_drop_target", "The application there does not accept dropped files"},
        {"refused", "The application declined the drop"},
        {"not_found", "The window is gone"},
        {"not_viewable", "The window is not visible on the endpoint"},
        {"timeout", "The endpoint did not answer in time"},
        {"busy", "Another drag and drop is in progress on the endpoint"},
        {"no_drag", "No drag left the remote window"},
        {"not_files", "The remote drag carries no files"},
        {"too_large", "The remote drag is too large"},
        {"unknown_transfer", "The endpoint lost the transfer"},
        {"transfer_failed", "The transfer failed"},
        {"expired", "The transfer expired"},
        {"protocol_error", "The endpoint broke the transfer protocol"},
        {"replaced", "The remote clipboard changed before every file was read"},
    };
    auto it = texts.find(token);
    return it == texts.end() ? (token.empty() ? std::string("Failed") : "Failed (" + token + ")") : it->second;
}

}  // namespace

// ------------------------------------------------------------------------------------------- RelaySource

Status RelaySource::read(const transfer::Entry& entry, std::uint64_t offset, std::span<std::uint8_t> out) {
    std::size_t done = 0;
    while (done < out.size()) {
        auto n = source_->read(entry.id, offset + done, out.subspan(done), std::chrono::seconds(120));
        if (!n)
            return std::unexpected(n.error());
        if (*n == 0)
            return fail(ErrorCode::IoError, transfer::reason::kSourceChanged);
        done += *n;
    }
    return {};
}

// ------------------------------------------------------------------------------------------- operations

struct TransferOps {
    using T = TransferRt;

    static TransferHub& hub(Core& c) { return *c.transfers_; }

    static TransferRt* byKey(Core& c, const std::string& key) {
        if (!c.transfers_)
            return nullptr;
        auto it = c.transfers_->items.find(key);
        return it == c.transfers_->items.end() ? nullptr : it->second.get();
    }
    static TransferRt* byWire(Core& c, const transfer::TransferId& id, const std::string& sessionKey) {
        if (!c.transfers_)
            return nullptr;
        for (auto& [k, t] : c.transfers_->items) {
            if (t->finished())
                continue;
            const bool mine = t->targetSession == sessionKey || t->sourceSession == sessionKey;
            if (mine && t->wire == id)
                return t.get();
        }
        return nullptr;
    }

    static std::string endpointName(Core& c, const std::string& endpointKey) {
        if (endpointKey.empty())
            return "This computer";
        auto it = c.endpoints_.find(endpointKey);
        return it == c.endpoints_.end() ? std::string("endpoint") : cleanText(it->second.display_name(), 80);
    }
    static std::string zoneName(Core& c, const std::string& endpointKey) {
        return clipboard::toString(endpointKey.empty() ? c.controllerZone_ : c.zoneOf(endpointKey));
    }
    static std::string tierOf(Core& c, const std::string& endpointKey) {
        auto it = c.endpoints_.find(endpointKey);
        if (it == c.endpoints_.end())
            return {};
        v1::EndpointStatus st;
        c.fillTier(it->second, &st);
        return st.tier();
    }
    static void fillParty(Core& c, v1::TransferParty* p, const std::string& endpointKey, const std::string& sessionKey,
                          std::uint64_t window) {
        p->set_endpoint_id(endpointKey);
        p->set_session_id(sessionKey);
        p->set_name(endpointName(c, endpointKey));
        p->set_zone(zoneName(c, endpointKey));
        if (!endpointKey.empty())
            p->set_tier(tierOf(c, endpointKey));
        p->set_window_id(window);
        if (window)
            if (auto* s = c.sessionByKey(sessionKey))
                if (auto w = s->windows.find(window); w != s->windows.end())
                    p->set_window_title(cleanText(w->second.title(), 120));
    }

    static void summarise(TransferRt& t) {
        std::uint32_t files = 0, dirs = 0, top = 0;
        for (const auto& e : t.manifest.entries) {
            (e.kind == transfer::EntryKind::Directory ? dirs : files)++;
            if (e.path.find('/') == std::string::npos)
                ++top;
        }
        t.t.set_top_level_count(top);
        t.t.set_file_count(files);
        t.t.set_directory_count(dirs);
        t.t.set_total_bytes(t.manifest.totalBytes());
        if (!t.manifest.entries.empty()) {
            const std::string& p = t.manifest.entries.front().path;
            t.t.set_first_name(cleanText(p.substr(0, p.find('/')), 255));
        }
    }

    // ---- lifecycle ---------------------------------------------------------------------------------------

    static TransferRt& create(Core& c, TransferRt::Kind kind, v1::TransferDirection dir,
                              std::optional<transfer::TransferId> id = {}) {
        auto& h = hub(c);
        auto t = std::make_unique<TransferRt>();
        t->id = id ? *id : transfer::TransferId::random();
        t->wire = t->id;
        t->key.assign(reinterpret_cast<const char*>(t->id.bytes.data()), t->id.bytes.size());
        t->kind = kind;
        t->createdMs = c.uptime_.elapsed();
        t->t.set_transfer_id(t->key);
        t->t.set_id_hex(t->id.str());
        t->t.set_direction(dir);
        t->t.set_eta_ms(-1);
        t->t.set_created_unix_ms(static_cast<std::uint64_t>(persist::nowMs()));
        TransferRt& ref = *t;
        h.items[t->key] = std::move(t);
        c.count("transfers_created");
        return ref;
    }

    static void publish(Core& c, TransferRt& t, bool force = true) {
        const qint64 now = c.uptime_.elapsed();
        if (!force && now - t.lastPublishMs < kPublishIntervalMs)
            return;
        t.lastPublishMs = now;
        v1::StateEvent ev;
        *ev.mutable_transfer_changed()->mutable_transfer() = t.t;
        c.broadcast(std::move(ev));
    }

    static void setState(Core& c, TransferRt& t, v1::TransferState s, const std::string& detail) {
        const bool changed = t.t.state() != s || t.t.state_detail() != detail;
        t.t.set_state(s);
        t.t.set_state_detail(detail);
        if (changed) {
            log::info(kLog, "transfer.state",
                      {{"transfer", t.id.str()}, {"state", stateName(s)}, {"mechanism", t.t.mechanism()}});
            publish(c, t);
        }
    }

    static void auditStart(Core& c, TransferRt& t) {
        if (t.startAudited)
            return;
        t.startAudited = true;
        const bool toRemote = t.t.direction() != v1::TRANSFER_DIRECTION_FROM_REMOTE;
        c.audit(storage::AuditEventType::FileTransfer, "file.transfer.start",
                toRemote ? t.targetEndpoint : t.sourceEndpoint, toRemote ? t.targetSession : t.sourceSession,
                {{"transfer", t.id.str()},
                 {"direction", directionName(t.t.direction())},
                 {"mechanism", t.t.mechanism()},
                 {"files", std::to_string(t.t.file_count())},
                 {"directories", std::to_string(t.t.directory_count())},
                 {"bytes", std::to_string(t.t.total_bytes())},
                 {"source_endpoint",
                  Uuid::fromBytes(t.sourceEndpoint) ? Uuid::fromBytes(t.sourceEndpoint)->toString() : "local"},
                 {"target_endpoint",
                  Uuid::fromBytes(t.targetEndpoint) ? Uuid::fromBytes(t.targetEndpoint)->toString() : "local"},
                 {"source_zone", t.t.source().zone()},
                 {"target_zone", t.t.target().zone()}});
    }

    static void auditEnd(Core& c, TransferRt& t, const char* outcome) {
        if (t.endAudited)
            return;
        t.endAudited = true;
        const bool toRemote = t.t.direction() != v1::TRANSFER_DIRECTION_FROM_REMOTE;
        std::map<std::string, std::string> d = {{"transfer", t.id.str()},
                                                {"direction", directionName(t.t.direction())},
                                                {"mechanism", t.t.mechanism()},
                                                {"outcome", outcome},
                                                {"files", std::to_string(t.t.file_count())},
                                                {"bytes", std::to_string(t.t.total_bytes())},
                                                {"bytes_done", std::to_string(t.t.bytes_done())},
                                                {"remote_reads", std::to_string(t.t.remote_reads())}};
        if (!t.t.error().empty())
            d["reason"] = t.t.error();
        c.audit(storage::AuditEventType::FileTransfer, t.startAudited ? "file.transfer.end" : "file.transfer.refused",
                toRemote ? t.targetEndpoint : t.sourceEndpoint, toRemote ? t.targetSession : t.sourceSession, d);
    }

    // Releases everything a finished transfer holds (descriptors, worker offers, staging of relays).
    static void release(Core& c, TransferRt& t) {
        t.rdpFds.clear();
        if (t.source)
            t.source->close();
        t.source.reset();
        if (t.kind == TransferRt::Kind::RdpPaste && t.offered)
            if (auto* s = c.sessionByKey(t.targetSession)) {
                v1::CoreToWorker m;
                m.mutable_file_clipboard_cancel()->set_transfer_id(t.key);
                c.sendToWorker(*s, m);
            }
        if (t.pull)
            if (auto* s = c.sessionByKey(t.sourceSession)) {
                v1::CoreToWorker m;
                m.mutable_remote_file_cancel()->set_list_id(t.pull->listId);
                c.sendToWorker(*s, m);
            }
        t.pull.reset();
        if (!t.relaySource.empty())
            if (auto* src = byKey(c, t.relaySource)) {
                src->dependents.erase(t.key);
                maybeDropRelayStaging(c, *src);
            }
    }

    static void maybeDropRelayStaging(Core& c, TransferRt& src) {
        if (!src.relayOnly || !src.dependents.empty() || !src.finished())
            return;
        if (src.receiver)
            src.receiver->discard();
        src.t.clear_local_paths();
        src.t.set_state_detail("Relayed; the copy on this computer was removed");
        publish(c, src);
        (void)c;
    }

    static void finish(Core& c, TransferRt& t, v1::TransferState s, const std::string& error, const std::string& text) {
        if (t.finished())
            return;
        t.t.set_error(cleanText(error, 64));
        t.t.set_error_text(cleanText(text, 300));
        t.t.set_finished_unix_ms(static_cast<std::uint64_t>(persist::nowMs()));
        t.t.set_rate_bytes_per_s(0);
        t.t.set_eta_ms(s == v1::TRANSFER_STATE_COMPLETE ? 0 : -1);
        if (s == v1::TRANSFER_STATE_COMPLETE) {
            t.t.set_bytes_done(std::max(t.t.bytes_done(), t.t.total_bytes()));
            t.t.set_files_done(t.t.file_count());
        }
        const char* outcome = s == v1::TRANSFER_STATE_COMPLETE    ? "complete"
                              : s == v1::TRANSFER_STATE_CANCELLED ? "cancelled"
                              : s == v1::TRANSFER_STATE_REFUSED   ? "refused"
                                                                  : "failed";
        std::string detail = s == v1::TRANSFER_STATE_COMPLETE ? t.t.state_detail() : text;
        if (s == v1::TRANSFER_STATE_COMPLETE) {
            if (t.t.direction() == v1::TRANSFER_DIRECTION_FROM_REMOTE)
                detail = "Saved on this computer";
            else if (t.kind == TransferRt::Kind::RdpPaste)
                detail = t.dropDone ? "Pasted" : "Read by the endpoint";
            else
                detail = t.dropWanted ? "Dropped" : "Staged on the endpoint";
        }
        t.t.set_state(s);
        t.t.set_state_detail(cleanText(detail, 300));
        c.count(std::string("transfers_") + outcome);
        log::info(kLog, "transfer.finished",
                  {{"transfer", t.id.str()},
                   {"outcome", outcome},
                   {"reason", t.t.error()},
                   {"files", t.t.file_count()},
                   {"bytes", t.t.total_bytes()}});
        auditEnd(c, t, outcome);
        release(c, t);
        publish(c, t);
        // Local receives: a notification (the shell turns it into a desktop notification).
        // (A drag-out is announced when its drag ends: until then the drop may still go to another remote window.)
        if (s == v1::TRANSFER_STATE_COMPLETE && t.t.direction() == v1::TRANSFER_DIRECTION_FROM_REMOTE && !t.relayOnly &&
            (t.kind != TransferRt::Kind::AgentDragOut || t.dragEnded))
            c.notify("info",
                     "Received " + countText(t.t.file_count(), t.t.directory_count()) + " (" +
                         humanBytes(t.t.total_bytes()) + ") from " + t.t.source().name(),
                     t.sourceEndpoint);
        else if (s == v1::TRANSFER_STATE_FAILED)
            c.notify("warning", "File transfer to " + t.t.target().name() + " failed: " + t.t.error_text(),
                     t.targetEndpoint);
        auto& h = hub(c);
        h.finishedOrder.push_back(t.key);
        // Relay targets that wait for this source (RDP) start now, or fail with it.
        if (!t.dependents.empty()) {
            const auto deps = t.dependents;
            for (const auto& k : deps)
                if (auto* d = byKey(c, k); d && !d->finished()) {
                    if (s == v1::TRANSFER_STATE_COMPLETE && d->relayWaitsForSource)
                        startRdpRelay(c, *d, t);
                    else if (s != v1::TRANSFER_STATE_COMPLETE)
                        finish(c, *d, v1::TRANSFER_STATE_FAILED, "source_failed",
                               "The source transfer ended: " + t.t.state_detail());
                }
        }
        maybeDropRelayStaging(c, t);
        // Retention: drop the oldest finished transfers.
        while (h.finishedOrder.size() > kKeepFinished) {
            const std::string old = h.finishedOrder.front();
            h.finishedOrder.pop_front();
            auto it = h.items.find(old);
            if (it == h.items.end())
                continue;
            if (!it->second->dependents.empty()) {
                h.finishedOrder.push_back(old);
                break;
            }
            v1::StateEvent ev;
            *ev.mutable_transfer_changed()->mutable_transfer() = it->second->t;
            ev.mutable_transfer_changed()->set_removed(true);
            h.items.erase(it);
            c.broadcast(std::move(ev));
        }
    }

    static void refuse(Core& c, TransferRt& t, const std::string& reason, const std::string& text) {
        log::info(kLog, "transfer.refused", {{"transfer", t.id.str()}, {"reason", reason}});
        finish(c, t, v1::TRANSFER_STATE_REFUSED, reason, text);
    }

    // ---- progress ----------------------------------------------------------------------------------------

    static void progress(Core& c, TransferRt& t, std::uint64_t bytesDone, std::uint32_t filesDone) {
        if (t.finished())
            return;
        const qint64 now = c.uptime_.elapsed();
        if (bytesDone < t.t.bytes_done() && t.t.direction() != v1::TRANSFER_DIRECTION_TO_REMOTE)
            bytesDone = t.t.bytes_done();
        t.t.set_bytes_done(bytesDone);
        t.t.set_files_done(filesDone);
        if (t.rateAtMs == 0) {
            t.rateAtMs = now;
            t.rateBytes = bytesDone;
        } else if (now - t.rateAtMs >= 500) {
            const double inst = static_cast<double>(bytesDone - std::min(bytesDone, t.rateBytes)) * 1000.0 /
                                static_cast<double>(now - t.rateAtMs);
            t.rate = t.rate <= 0 ? inst : 0.6 * t.rate + 0.4 * inst;
            t.rateAtMs = now;
            t.rateBytes = bytesDone;
            t.t.set_rate_bytes_per_s(static_cast<std::uint64_t>(t.rate));
            const std::uint64_t left = t.t.total_bytes() > bytesDone ? t.t.total_bytes() - bytesDone : 0;
            t.t.set_eta_ms(t.rate > 1 ? static_cast<std::int64_t>(static_cast<double>(left) * 1000.0 / t.rate) : -1);
        }
        publish(c, t, false);
    }

    // ---- policy ------------------------------------------------------------------------------------------

    enum class Verdict { Allow, Confirm, Refuse };
    struct Decision {
        Verdict v = Verdict::Allow;
        std::string reason, text;
    };

    static Decision decide(Core& c, const std::string& sourceEndpoint, const std::string& targetEndpoint,
                           SessionRt* target) {
        if (c.shieldActive())
            return {Verdict::Refuse, "refused_shield",
                    "File transfers are blocked while the shield is up or this computer is locked"};
        if (target && option(target->profile, "view_only", "true"))
            return {Verdict::Refuse, "refused_view_only",
                    "The connection to " + endpointName(c, target->endpointKey) + " is view-only"};
        // The clipboard trust matrix decides; crossing zones always asks first (ADR 0012), even where the matrix
        // would let text through silently, and a zone that asks for itself (production) asks for files too.
        const auto src = sourceEndpoint.empty() ? c.controllerZone_ : c.zoneOf(sourceEndpoint);
        const auto dst = targetEndpoint.empty() ? c.controllerZone_ : c.zoneOf(targetEndpoint);
        const auto rule = c.broker_.config().policy.rule(src, dst);
        if (rule.verdict == clipboard::TransferVerdict::Deny)
            return {Verdict::Refuse, "refused_zone",
                    std::string("The trust-zone policy does not allow files from ") + clipboard::toString(src) +
                        " to " + clipboard::toString(dst)};
        if (src == dst && rule.verdict == clipboard::TransferVerdict::Allow)
            return {};
        return {Verdict::Confirm, src == dst ? "zone_requires_confirmation" : "cross_zone", {}};
    }

    static std::string confirmationText(Core&, const TransferRt& t) {
        return "Copy " + countText(t.t.file_count(), t.t.directory_count()) + " (" + humanBytes(t.t.total_bytes()) +
               ") from " + t.t.source().name() + " (" + t.t.source().zone() + ") to " + t.t.target().name() + " (" +
               t.t.target().zone() + ")?";
    }

    static void askConfirmation(Core& c, TransferRt& t) {
        t.held = true;
        t.confirmDeadlineMs = c.uptime_.elapsed() + c.options_.transferConfirmTimeoutMs;
        t.t.set_confirmation_text(confirmationText(c, t));
        setState(c, t, v1::TRANSFER_STATE_AWAITING_CONFIRMATION, "Waiting for your confirmation (crosses trust zones)");
        v1::StateEvent ev;
        *ev.mutable_transfer_confirmation()->mutable_transfer() = t.t;
        ev.mutable_transfer_confirmation()->set_expires_in_ms(
            static_cast<std::uint32_t>(c.options_.transferConfirmTimeoutMs));
        c.broadcast(std::move(ev));
        c.count("transfer_confirmations_requested");
    }

    // ---- targets -----------------------------------------------------------------------------------------

    enum class Route { Agent, Rdp, Vnc, None };
    static Route routeOf(const SessionRt& s, std::string* why) {
        if (s.agent && s.agent->protocolVersion() >= 4 && s.agent->capabilities().transfer)
            return Route::Agent;
        // What the worker says it speaks (the mock worker stands in for RDP / VNC in tests), else the profile.
        const auto proto =
            s.haveCaps && s.caps.protocol() != v1::PROTOCOL_UNSPECIFIED ? s.caps.protocol() : s.profile.protocol();
        if (proto == v1::PROTOCOL_RDP)
            return Route::Rdp;
        if (proto == v1::PROTOCOL_VNC) {
            *why = s.agent ? "Not supported: the endpoint's agent has no file transfer (protocol v4)"
                           : "Not supported: VNC has no file transfer channel";
            return Route::Vnc;
        }
        *why = "Not supported by this connection";
        return Route::None;
    }

    static SessionRt* resolveTarget(Core& c, const std::string& sessionKey, const std::string& endpointKey) {
        if (!sessionKey.empty())
            return c.sessionByKey(sessionKey);
        if (!endpointKey.empty())
            return c.sessionForEndpoint(endpointKey);
        return nullptr;
    }

    // Opens every file of a manifest whose local paths are known (index-aligned) for an RDP target.
    static Status openRdpFds(TransferRt& t, const std::vector<std::string>& paths) {
        for (std::size_t i = 0; i < t.manifest.entries.size(); ++i) {
            const auto& e = t.manifest.entries[i];
            if (e.kind != transfer::EntryKind::File)
                continue;
            auto fd = transfer::openSourceFile(paths[i], e.size);
            if (!fd)
                return std::unexpected(fd.error());
            t.rdpFds[e.id] = std::move(*fd);
        }
        return {};
    }

    // RDP: the Windows names of the list (sanitised, collision-free, '/'-separated; <= 259 UTF-16 units each).
    static Result<std::vector<std::string>> windowsNames(const transfer::Manifest& m) {
        auto names = transfer::localPaths(m, transfer::TargetOs::Windows);
        if (!names)
            return names;
        for (const auto& n : *names) {
            auto units = transfer::utf16Units(n);
            if (!units || *units > kMaxWindowsPathUnits)
                return fail(ErrorCode::ResourceExhausted, "path_too_long");
        }
        return names;
    }

    // Sends the list and the descriptors to the RDP worker; the worker announces FileGroupDescriptorW once it has
    // every descriptor and (paste) clicks + Ctrl+V at the drop point.
    static Status offerToRdp(Core& c, TransferRt& t, SessionRt& s, bool paste, std::uint64_t window, std::int32_t x,
                             std::int32_t y) {
        auto names = windowsNames(t.manifest);
        if (!names)
            return std::unexpected(names.error());
        v1::CoreToWorker m;
        auto* o = m.mutable_file_clipboard_offer();
        o->set_transfer_id(t.key);
        std::uint32_t fdCount = 0;
        for (std::size_t i = 0; i < t.manifest.entries.size(); ++i) {
            const auto& e = t.manifest.entries[i];
            auto* fe = o->add_entries();
            fe->set_index(static_cast<std::uint32_t>(i));
            fe->set_path((*names)[i]);
            fe->set_directory(e.kind == transfer::EntryKind::Directory);
            fe->set_size(e.size);
            fe->set_mtime_ns(e.mtimeNs);
            if (e.kind == transfer::EntryKind::File)
                ++fdCount;
        }
        o->set_fd_count(fdCount);
        o->set_paste(paste);
        // Desktop coordinates: a RemoteApp window's rect is in remote desktop pixels.
        std::int32_t dx = x, dy = y;
        if (window)
            if (auto w = s.windows.find(window); w != s.windows.end()) {
                dx += w->second.rect().x();
                dy += w->second.rect().y();
            }
        o->set_window_id(window);
        o->set_x(dx);
        o->set_y(dy);
        if (!c.sendToWorker(s, m))
            return fail(ErrorCode::Unavailable, "disconnected");
        // Descriptors, four per message (the IPC limit), in manifest order.
        std::vector<std::pair<std::uint32_t, int>> batch;
        auto flush = [&]() -> bool {
            if (batch.empty())
                return true;
            v1::CoreToWorker fm;
            fm.set_sequence(++s.txSeq);
            auto* f = fm.mutable_file_clipboard_fds();
            f->set_transfer_id(t.key);
            std::vector<int> fds;
            for (auto [idx, fd] : batch) {
                f->add_entry_index(idx);
                fds.push_back(fd);
            }
            batch.clear();
            return s.worker && s.worker->isOpen() && s.worker->sendWithFds(fm, fds).has_value();
        };
        for (std::size_t i = 0; i < t.manifest.entries.size(); ++i) {
            const auto& e = t.manifest.entries[i];
            if (e.kind != transfer::EntryKind::File)
                continue;
            auto it = t.rdpFds.find(e.id);
            if (it == t.rdpFds.end())
                return fail(ErrorCode::Internal, "descriptor missing");
            batch.emplace_back(static_cast<std::uint32_t>(i), it->second.get());
            if (batch.size() == ipc::kMaxFdsPerMessage && !flush())
                return fail(ErrorCode::Unavailable, "disconnected");
        }
        if (!flush())
            return fail(ErrorCode::Unavailable, "disconnected");
        t.offered = true;
        // The worker holds duplicates now; ours are closed (nothing else may read through this transfer).
        t.rdpFds.clear();
        return {};
    }

    // After policy (and confirmation): put the bytes in motion.
    static void begin(Core& c, TransferRt& t) {
        if (t.finished())
            return;
        t.held = false;
        SessionRt* s = c.sessionByKey(t.targetSession);
        if (!s || !session::isConnected(s->sm.state()))
            return finish(c, t, v1::TRANSFER_STATE_FAILED, "disconnected", "The endpoint is not connected");
        if (t.viaAgent) {
            if (!s->agent)
                return finish(c, t, v1::TRANSFER_STATE_FAILED, "disconnected", "The endpoint's agent is not connected");
            auto caps = s->agent->capabilities();
            if (!t.offered || (t.speculative && !t.dropWanted)) {
                if (!t.offered) {
                    if (!t.speculative || t.dropWanted)
                        auditStart(c, t);
                    auto id = s->agent->offerFiles(t.manifest, t.source, t.speculative && !t.dropWanted);
                    if (!id)
                        return finish(c, t, v1::TRANSFER_STATE_FAILED, "offer_failed",
                                      "The agent refused the files: " + id.error().message);
                    t.wire = *id;
                    t.offered = true;
                    t.speculative = t.speculative && !t.dropWanted;
                }
                if (!t.dropWanted) {
                    setState(c, t, v1::TRANSFER_STATE_SPECULATIVE, "Ready to drop on " + t.t.target().name());
                    return;
                }
            }
            auditStart(c, t);
            t.speculative = false;  // committed (the drop commits a speculative offer on the agent too)
            if (t.dropWanted && t.t.target().window_id() && caps.dropInject) {
                const bool lazy = caps.lazyTree;
                t.t.set_lazy(lazy);
                t.t.set_mechanism(t.kind == TransferRt::Kind::Relay ? "relay"
                                  : lazy                            ? "agent_lazy_drop"
                                                                    : "agent_drop");
                auto req =
                    s->agent->drop(t.t.target().window_id(), seamless::Point{t.t.drop_x(), t.t.drop_y()}, t.wire);
                if (!req)
                    return finish(c, t, v1::TRANSFER_STATE_FAILED, "drop_failed",
                                  "The drop could not be sent: " + req.error().message);
                t.dropReq = *req;
                setState(c, t, v1::TRANSFER_STATE_TRANSFERRING, lazy ? "Dropping…" : "Copying — drops when ready");
            } else {
                t.dropWanted = false;  // stage only (no window, or the agent cannot inject drops)
                setState(c, t, v1::TRANSFER_STATE_TRANSFERRING, "Copying to " + t.t.target().name());
            }
            return;
        }
        // RDP
        if (t.kind == TransferRt::Kind::RdpPaste || t.kind == TransferRt::Kind::Relay) {
            auditStart(c, t);
            const bool paste = t.dropWanted && t.t.auto_paste();
            if (auto st = offerToRdp(c, t, *s, paste, t.t.target().window_id(), t.t.drop_x(), t.t.drop_y()); !st)
                return finish(c, t, v1::TRANSFER_STATE_FAILED,
                              st.error().message == "path_too_long" ? "path_too_long" : "offer_failed",
                              st.error().message == "path_too_long"
                                  ? "A path is longer than Windows allows (259 characters)"
                                  : "The files could not be handed to the RDP session: " + st.error().message);
            setState(c, t, v1::TRANSFER_STATE_TRANSFERRING,
                     paste ? "Placing the files on the remote clipboard…"
                           : "Placing the files on the remote clipboard (paste with Ctrl+V)");
        }
    }

    // RDP target of a relay: the source is staged on this computer now; open its files.
    static void startRdpRelay(Core& c, TransferRt& d, TransferRt& src) {
        d.relayWaitsForSource = false;
        if (!src.receiver)
            return finish(c, d, v1::TRANSFER_STATE_FAILED, "source_failed",
                          "The source files are not on this computer");
        std::vector<std::string> paths;
        const auto base = src.receiver->filesPath();
        for (const auto& lp : src.receiver->localPaths())
            paths.push_back(base + "/" + lp);
        if (auto st = openRdpFds(d, paths); !st)
            return finish(c, d, v1::TRANSFER_STATE_FAILED, "source_changed",
                          "The relayed files could not be opened: " + st.error().message);
        begin(c, d);
    }

    // ---- requests ----------------------------------------------------------------------------------------

    static Result<TransferRt*> start(Core& c, const v1::StartTransferRequest& req) {
        auto& h = hub(c);
        std::size_t live = 0;
        for (auto& [k, t] : h.items)
            live += t->finished() ? 0 : 1;
        // Commit / accept an existing transfer.
        if (!req.transfer_id().empty()) {
            TransferRt* t = byKey(c, req.transfer_id());
            if (!t)
                return fail(ErrorCode::NotFound, "unknown transfer");
            if (t->finished())
                return fail(ErrorCode::InvalidArgument, "the transfer has ended");
            if (t->t.state() == v1::TRANSFER_STATE_OFFERED)
                return acceptOffered(c, *t);
            if (t->t.direction() == v1::TRANSFER_DIRECTION_FROM_REMOTE)
                return fail(ErrorCode::InvalidArgument, "not a drop");
            const std::string newTarget =
                !req.target_session_id().empty() ? req.target_session_id()
                : !req.target_endpoint_id().empty() && c.sessionForEndpoint(req.target_endpoint_id())
                    ? c.sessionForEndpoint(req.target_endpoint_id())->key
                    : t->targetSession;
            if (newTarget != t->targetSession) {
                // Dropped somewhere else than where it hovered: start over there.
                v1::StartTransferRequest again = req;
                again.clear_transfer_id();
                for (const auto& p : t->localPaths)
                    again.add_local_paths(p);
                if (!t->relaySource.empty())
                    again.set_source_transfer_id(t->relaySource);
                cancel(c, *t, "retargeted");
                return start(c, again);
            }
            if (!req.drop())
                return t;
            t->dropWanted = true;
            t->t.set_drop_x(req.x());
            t->t.set_drop_y(req.y());
            if (req.target_window_id())
                fillParty(c, t->t.mutable_target(), t->targetEndpoint, t->targetSession, req.target_window_id());
            if (t->held) {
                askConfirmation(c, *t);
                return t;
            }
            begin(c, *t);
            return t;
        }
        if (live >= kMaxLive)
            return fail(ErrorCode::ResourceExhausted, "too many transfers in progress");
        SessionRt* target = resolveTarget(c, req.target_session_id(), req.target_endpoint_id());
        if (!target)
            return fail(ErrorCode::NotFound, "no session for the target endpoint");
        // Source: local paths or a FROM_REMOTE transfer (relay).
        TransferRt* src = nullptr;
        if (!req.source_transfer_id().empty()) {
            src = byKey(c, req.source_transfer_id());
            if (!src || src->t.direction() != v1::TRANSFER_DIRECTION_FROM_REMOTE)
                return fail(ErrorCode::NotFound, "unknown source transfer");
            if (src->sourceSession == target->key)
                return fail(ErrorCode::InvalidArgument, "source and target are the same endpoint");
        } else {
            if (req.local_paths_size() == 0)
                return fail(ErrorCode::InvalidArgument, "no files");
            if (static_cast<std::size_t>(req.local_paths_size()) > kMaxPaths)
                return fail(ErrorCode::ResourceExhausted, "too many paths");
        }
        TransferRt& t = create(c, src ? TransferRt::Kind::Relay : TransferRt::Kind::AgentDrop,
                               src ? v1::TRANSFER_DIRECTION_RELAY : v1::TRANSFER_DIRECTION_TO_REMOTE);
        t.targetSession = target->key;
        t.targetEndpoint = target->endpointKey;
        t.speculative = req.speculative() && !req.drop();
        t.t.set_was_speculative(t.speculative);
        t.dropWanted = req.drop();
        t.t.set_drop_x(req.x());
        t.t.set_drop_y(req.y());
        t.autoPaste = req.auto_paste();
        fillParty(c, t.t.mutable_target(), target->endpointKey, target->key, req.target_window_id());
        if (src) {
            t.sourceSession = src->sourceSession;
            t.sourceEndpoint = src->sourceEndpoint;
            t.relaySource = src->key;
            fillParty(c, t.t.mutable_source(), src->sourceEndpoint, src->sourceSession, src->t.source().window_id());
            t.t.set_source_transfer_id(src->key);
            t.manifest = src->manifest;
        } else {
            fillParty(c, t.t.mutable_source(), {}, {}, 0);
            std::vector<std::string> paths;
            for (const auto& p : req.local_paths()) {
#ifdef _WIN32  // C:\... / C:/... / \\server\share\... (UTF-8: the executables use the UTF-8 code page)
                const bool absolute = !p.empty() && platform::pathFromUtf8(p).is_absolute();
#else
                const bool absolute = !p.empty() && p.front() == '/';
#endif
                if (!absolute || p.find('\0') != std::string::npos) {
                    refuse(c, t, "bad_path", "Only local files can be dropped");
                    return &t;
                }
                paths.push_back(p);
            }
            auto local = transfer::buildManifest(paths);
            if (!local) {
                refuse(c, t, local.error().code == ErrorCode::ResourceExhausted ? "limit_exceeded" : "bad_path",
                       local.error().code == ErrorCode::ResourceExhausted
                           ? "Too many files or too much data (limit: 10 000 files, 20 GiB)"
                           : "The files cannot be sent: " + local.error().message);
                return &t;
            }
            t.manifest = local->manifest;
            t.localPaths = local->localPaths;
            if (!local->skipped.empty())
                t.t.set_state_detail(std::to_string(local->skipped.size()) +
                                     " item(s) skipped (links or special files)");
        }
        summarise(t);
        if (t.manifest.entries.empty()) {
            refuse(c, t, "nothing_to_send", "Nothing to send (only links or special files)");
            return &t;
        }
        // Route.
        std::string why;
        const Route route = routeOf(*target, &why);
        if (route == Route::Vnc || route == Route::None) {
            refuse(c, t, "unsupported_vnc", why);
            return &t;
        }
        if (!session::isConnected(target->sm.state())) {
            refuse(c, t, "disconnected", "The endpoint is not connected");
            return &t;
        }
        if (route == Route::Agent) {
            t.viaAgent = true;
            // A drop on the whole desktop (a tile): the agent needs a window. Take the topmost one under the point
            // and make the point window-local.
            if (t.dropWanted && req.target_window_id() == 0) {
                const v1::RemoteWindow* best = nullptr;
                for (const auto& [wid, w] : target->windows) {
                    const auto& rc = w.rect();
                    if ((w.state_flags() & v1::WINDOW_STATE_FLAG_MINIMIZED) || req.x() < rc.x() || req.y() < rc.y() ||
                        req.x() >= rc.x() + static_cast<std::int32_t>(rc.width()) ||
                        req.y() >= rc.y() + static_cast<std::int32_t>(rc.height()))
                        continue;
                    if (!best || w.z_order() < best->z_order())
                        best = &w;
                }
                if (best) {
                    t.t.set_drop_x(req.x() - best->rect().x());
                    t.t.set_drop_y(req.y() - best->rect().y());
                    fillParty(c, t.t.mutable_target(), target->endpointKey, target->key, best->window_id());
                }
            }
            t.t.set_mechanism(src ? "relay" : "agent_drop");
            if (src) {
                if (src->receiver)
                    t.source = std::make_shared<RelaySource>(src->receiver);
                else
                    t.waitReceiver = true;
                t.t.set_lazy(target->agent->capabilities().lazyTree);
            }
        } else {  // RDP
            t.kind = src ? TransferRt::Kind::Relay : TransferRt::Kind::RdpPaste;
            const auto dir = target->profile.clipboard_policy().direction();
            if (!target->caps.clipboard().files()) {
                refuse(c, t, "unsupported_rdp_files",
                       "The RDP session does not offer file clipboard (cliprdr file streams)");
                return &t;
            }
            if (dir != v1::CLIPBOARD_DIRECTION_TO_REMOTE && dir != v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL) {
                refuse(c, t, "refused_clipboard",
                       "Clipboard to the remote is off for " + t.t.target().name() +
                           " (remotewm endpoint add --clipboard to-remote|both)");
                return &t;
            }
            if (auto names = windowsNames(t.manifest); !names) {
                refuse(c, t, "path_too_long", "A path is longer than Windows allows (259 characters)");
                return &t;
            }
            const std::string pasteOpt = optionOr(target->profile, "file_auto_paste", "on");
            const bool paste = req.auto_paste() == "on" || (req.auto_paste().empty() && pasteOpt != "off");
            t.t.set_auto_paste(paste);
            t.t.set_mechanism(src ? "relay" : paste ? "rdp_paste" : "rdp_clipboard");
            if (!t.dropWanted && t.speculative) {
                // Hover over an RDP window: nothing is announced (that would replace the remote clipboard).
            }
        }
        // Policy before any byte moves.
        const Decision d = decide(c, t.sourceEndpoint, t.targetEndpoint, target);
        if (d.v == Verdict::Refuse) {
            refuse(c, t, d.reason, d.text);
            return &t;
        }
        // Local files are opened NOW (drag time); nothing else can be read through this transfer.
        if (!src) {
            if (route == Route::Agent) {
                transfer::LocalManifest lm;
                lm.manifest = t.manifest;
                lm.localPaths = t.localPaths;
                auto fs = transfer::FdFileSource::openAll(lm);
                if (!fs) {
                    refuse(c, t, "source_changed", "A file could not be opened: " + fs.error().message);
                    return &t;
                }
                t.source = *fs;
            } else if (auto st = openRdpFds(t, t.localPaths); !st) {
                refuse(c, t, "source_changed", "A file could not be opened: " + st.error().message);
                return &t;
            }
        } else {
            src->dependents.insert(t.key);
            if (route == Route::Rdp && !src->finished())
                t.relayWaitsForSource = true;
            // RDP clipboard files still on offer: fetching them is part of this relay.
            if (src->t.state() == v1::TRANSFER_STATE_OFFERED) {
                src->relayOnly = true;
                (void)acceptOffered(c, *src);
                if (src->finished()) {
                    finish(c, t, v1::TRANSFER_STATE_FAILED, "source_failed",
                           "The source files could not be fetched: " + src->t.error_text());
                    return &t;
                }
                if (src->receiver && t.viaAgent) {
                    t.source = std::make_shared<RelaySource>(src->receiver);
                    t.waitReceiver = false;
                }
            }
        }
        if (d.v == Verdict::Confirm) {
            t.held = true;
            if (t.dropWanted)
                askConfirmation(c, t);
            else
                setState(c, t, v1::TRANSFER_STATE_SPECULATIVE,
                         "Drop to copy (needs your confirmation: crosses trust zones)");
            return &t;
        }
        if (route == Route::Rdp && !t.dropWanted) {
            setState(c, t, v1::TRANSFER_STATE_SPECULATIVE,
                     std::string(t.t.auto_paste() ? "Paste into " : "Copy to the clipboard of ") + t.t.target().name() +
                         (tierOf(c, t.targetEndpoint) == "agentless_rdp_remoteapp" ? " (RemoteApp)" : ""));
            return &t;
        }
        if (t.relayWaitsForSource || t.waitReceiver) {
            setState(c, t, v1::TRANSFER_STATE_TRANSFERRING, "Waiting for the files from " + t.t.source().name());
            auditStart(c, t);
            return &t;
        }
        begin(c, t);
        return &t;
    }

    static Status cancel(Core& c, TransferRt& t, const std::string& why) {
        if (t.finished())
            return {};
        if (t.offered || t.receiver) {
            SessionRt* s = c.sessionByKey(t.t.direction() == v1::TRANSFER_DIRECTION_FROM_REMOTE ? t.sourceSession
                                                                                                : t.targetSession);
            if (s && s->agent && (t.viaAgent || t.kind == TransferRt::Kind::AgentDragOut))
                (void)s->agent->cancelTransfer(t.wire);
            if (s && s->agent && t.kind == TransferRt::Kind::AgentDragOut && !t.dragEnded) {
                (void)s->agent->endDragOut(t.wire, false);
                t.dragEnded = true;
            }
        }
        if (t.pull && t.receiver)
            t.receiver->cancel(transfer::reason::kUser);
        finish(c, t, v1::TRANSFER_STATE_CANCELLED, "cancelled",
               why == "retargeted" ? "Dropped elsewhere" : "Cancelled");
        return {};
    }

    static Status confirm(Core& c, TransferRt& t, bool allow) {
        if (t.finished())
            return fail(ErrorCode::InvalidArgument, "the transfer has ended");
        if (t.t.state() != v1::TRANSFER_STATE_AWAITING_CONFIRMATION)
            return fail(ErrorCode::InvalidArgument, "nothing to confirm");
        c.audit(storage::AuditEventType::ClipboardCrossZone,
                allow ? "file.transfer.confirmed" : "file.transfer.declined",
                t.t.direction() == v1::TRANSFER_DIRECTION_FROM_REMOTE ? t.sourceEndpoint : t.targetEndpoint,
                t.t.direction() == v1::TRANSFER_DIRECTION_FROM_REMOTE ? t.sourceSession : t.targetSession,
                {{"transfer", t.id.str()}, {"source_zone", t.t.source().zone()}, {"target_zone", t.t.target().zone()}});
        if (!allow) {
            finish(c, t, v1::TRANSFER_STATE_REFUSED, "declined", "You declined the transfer");
            return {};
        }
        if (c.shieldActive()) {
            finish(c, t, v1::TRANSFER_STATE_REFUSED, "refused_shield",
                   "File transfers are blocked while the shield is up or this computer is locked");
            return {};
        }
        t.held = false;
        if (t.kind == TransferRt::Kind::RdpIn) {
            beginPull(c, t);
        } else if (t.kind == TransferRt::Kind::AgentDragOut) {
            beginDragOutPull(c, t);
        } else if (t.relayWaitsForSource || t.waitReceiver) {
            setState(c, t, v1::TRANSFER_STATE_TRANSFERRING, "Waiting for the files from " + t.t.source().name());
            auditStart(c, t);
        } else {
            begin(c, t);
        }
        return {};
    }

    // ---- remote -> this computer: RDP clipboard files ---------------------------------------------------

    static void onRemoteFileList(Core& c, SessionRt& s, const v1::RemoteFileList& list) {
        auto& h = hub(c);
        // A new remote clipboard replaces the files on offer from this session (accepted pulls keep going: the
        // worker keeps the old list's clipDataId alive while they read).
        if (auto it = h.rdpOffered.find(s.key); it != h.rdpOffered.end()) {
            if (auto* old = byKey(c, it->second); old && old->t.state() == v1::TRANSFER_STATE_OFFERED) {
                old->t.set_state(v1::TRANSFER_STATE_CANCELLED);
                old->t.set_state_detail("The remote clipboard changed");
                v1::StateEvent ev;
                *ev.mutable_transfer_changed()->mutable_transfer() = old->t;
                ev.mutable_transfer_changed()->set_removed(true);
                h.items.erase(it->second);
                c.broadcast(std::move(ev));
            }
            h.rdpOffered.erase(it);
        }
        if (list.cleared() || list.entries_size() == 0 || c.shieldActive() || list.list_id().size() != 16)
            return;
        const auto dir = s.profile.clipboard_policy().direction();
        if (dir != v1::CLIPBOARD_DIRECTION_FROM_REMOTE && dir != v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL)
            return;
        TransferRt& t = create(c, TransferRt::Kind::RdpIn, v1::TRANSFER_DIRECTION_FROM_REMOTE);
        t.sourceSession = s.key;
        t.sourceEndpoint = s.endpointKey;
        t.pull = std::make_unique<RdpPull>();
        t.pull->listId = list.list_id();
        t.t.set_mechanism("rdp_clipboard_in");
        fillParty(c, t.t.mutable_source(), s.endpointKey, s.key, 0);
        fillParty(c, t.t.mutable_target(), {}, {}, 0);
        // Manifest: cliprdr lists parents before children (Explorer does); missing parents are added.
        std::set<std::string> dirs;
        std::uint32_t synth = 1u << 24;
        for (const auto& e : list.entries()) {
            transfer::Entry en;
            en.id = e.index() + 1;
            en.path = e.path();
            en.kind = e.directory() ? transfer::EntryKind::Directory : transfer::EntryKind::File;
            en.size = e.directory() ? 0 : e.size();
            en.mtimeNs = e.mtime_ns();
            for (std::size_t p = en.path.find('/'); p != std::string::npos; p = en.path.find('/', p + 1)) {
                const std::string parent = en.path.substr(0, p);
                if (dirs.insert(parent).second) {
                    bool listed = false;
                    for (const auto& x : t.manifest.entries)
                        listed = listed || x.path == parent;
                    if (!listed)
                        t.manifest.entries.push_back({synth++, parent, transfer::EntryKind::Directory, 0, 0});
                }
            }
            if (e.directory())
                dirs.insert(en.path);
            t.manifest.entries.push_back(en);
            t.pull->entryToIndex[en.id] = e.index();
        }
        summarise(t);
        if (auto st = transfer::validateManifest(t.manifest); !st) {
            log::warn(kLog, "transfer.rdp_list_invalid",
                      {{"session", s.id.toString()}, {"reason", st.error().message}});
            refuse(c, t, "limit_exceeded",
                   "The files copied on " + t.t.source().name() + " cannot be received: " + st.error().message);
            return;
        }
        h.rdpOffered[s.key] = t.key;
        setState(c, t, v1::TRANSFER_STATE_OFFERED,
                 countText(t.t.file_count(), t.t.directory_count()) + " copied on " + t.t.source().name());
    }

    static Result<TransferRt*> acceptOffered(Core& c, TransferRt& t) {
        SessionRt* s = c.sessionByKey(t.sourceSession);
        if (!s || !session::isConnected(s->sm.state())) {
            finish(c, t, v1::TRANSFER_STATE_FAILED, "disconnected", "The endpoint is not connected");
            return &t;
        }
        hub(c).rdpOffered.erase(t.sourceSession);
        const Decision d = decide(c, t.sourceEndpoint, {}, nullptr);
        if (d.v == Verdict::Refuse) {
            refuse(c, t, d.reason, d.text);
            return &t;
        }
        if (d.v == Verdict::Confirm) {
            askConfirmation(c, t);
            return &t;
        }
        beginPull(c, t);
        return &t;
    }

    static void beginPull(Core& c, TransferRt& t) {
        auto& h = hub(c);
        if (!h.drops)
            return finish(c, t, v1::TRANSFER_STATE_FAILED, "io_error", "No staging directory: " + h.dropsError);
        transfer::Offer offer{t.id, t.manifest, false};
        transfer::ReceiverOptions o;
        o.readBytes = kRdpReadBytes;
        o.windowBytes = 4u << 20;
        o.parallelFiles = 1;  // cliprdr serves one request at a time anyway
        auto r = transfer::Receiver::create(offer, h.drops, o);
        if (!r)
            return finish(c, t, v1::TRANSFER_STATE_FAILED, "io_error",
                          "The files cannot be staged: " + r.error().message);
        t.receiver = *r;
        t.t.set_staging_dir(t.receiver->filesPath());
        t.t.clear_local_paths();
        for (const auto& p : t.receiver->topLevelPaths())
            t.t.add_local_paths(p);
        auditStart(c, t);
        setState(c, t, v1::TRANSFER_STATE_TRANSFERRING, "Copying from " + t.t.source().name());
        pumpPull(c, t);
    }

    static void pumpPull(Core& c, TransferRt& t) {
        if (!t.pull || !t.receiver || t.finished())
            return;
        SessionRt* s = c.sessionByKey(t.sourceSession);
        if (!s)
            return;
        for (auto& m : t.receiver->poll()) {
            if (auto* rr = std::get_if<transfer::ReadRequest>(&m)) {
                auto idx = t.pull->entryToIndex.find(rr->entry);
                if (idx == t.pull->entryToIndex.end()) {
                    (void)t.receiver->handle(transfer::ReadFailed{t.id, rr->req, transfer::reason::kBadRange});
                    continue;
                }
                const std::uint64_t req = t.pull->nextReq++;
                t.pull->outstanding[req] = {*rr};
                v1::CoreToWorker w;
                auto* rf = w.mutable_remote_file_read();
                rf->set_list_id(t.pull->listId);
                rf->set_request_id(req);
                rf->set_index(idx->second);
                rf->set_offset(rr->offset);
                rf->set_length(rr->length);
                if (!c.sendToWorker(*s, w))
                    t.receiver->setConnected(false);
                t.t.set_remote_reads(t.t.remote_reads() + 1);
            } else if (auto* dr = std::get_if<transfer::DigestRequest>(&m)) {
                auto& hsh = t.pull->hashes[dr->entry];
                hsh.digestWanted = true;
                answerDigest(t, dr->entry);
            } else if (std::get_if<transfer::Complete>(&m)) {
                // everything staged and verified
            } else if (auto* cn = std::get_if<transfer::Cancel>(&m)) {
                (void)cn;
            }
        }
        const auto st = t.receiver->state();
        const auto pr = t.receiver->progress();
        progress(c, t, pr.bytesReceived, pr.filesComplete);
        if (st == transfer::Receiver::State::Complete)
            finish(c, t, v1::TRANSFER_STATE_COMPLETE, {}, {});
        else if (st == transfer::Receiver::State::Failed) {
            const std::string e = t.receiver->error();
            t.receiver->discard();
            t.t.clear_local_paths();
            finish(c, t, v1::TRANSFER_STATE_FAILED, e, reasonText(e));
        }
    }

    static void answerDigest(TransferRt& t, std::uint32_t entry) {
        auto& hsh = t.pull->hashes[entry];
        const auto* e = t.manifest.find(entry);
        if (!e || !hsh.digestWanted || hsh.upTo != e->size)
            return;
        hsh.digestWanted = false;
        transfer::DigestReply d{t.id, entry, hsh.sha.finish()};
        (void)t.receiver->handle(d);
    }

    static void onRemoteFileData(Core& c, SessionRt& s, const v1::RemoteFileData& data) {
        for (auto& [k, tp] : hub(c).items) {
            TransferRt& t = *tp;
            if (!t.pull || t.sourceSession != s.key || t.pull->listId != data.list_id())
                continue;
            auto it = t.pull->outstanding.find(data.request_id());
            if (it == t.pull->outstanding.end())
                return;
            const transfer::ReadRequest rr = it->second.read;
            t.pull->outstanding.erase(it);
            if (!t.receiver || t.finished())
                return;
            if (data.has_error() && data.error().code() != v1::ERROR_CODE_OK) {
                (void)t.receiver->handle(transfer::ReadFailed{t.id, rr.req, transfer::reason::kIo});
            } else {
                // Hash in order (bounded: chunks ahead of the contiguous prefix wait in `early`).
                auto& hsh = t.pull->hashes[rr.entry];
                const auto& bytes = data.data();
                if (rr.offset == hsh.upTo) {
                    hsh.sha.update(bytes.data(), bytes.size());
                    hsh.upTo += bytes.size();
                    for (auto e = hsh.early.find(hsh.upTo); e != hsh.early.end(); e = hsh.early.find(hsh.upTo)) {
                        hsh.sha.update(e->second.data(), e->second.size());
                        hsh.upTo += e->second.size();
                        hsh.early.erase(e);
                    }
                } else if (rr.offset > hsh.upTo && hsh.early.size() < 256) {
                    hsh.early[rr.offset].assign(bytes.begin(), bytes.end());
                }
                transfer::Data d;
                d.id = t.id;
                d.req = rr.req;
                d.entry = rr.entry;
                d.offset = rr.offset;
                d.bytes.assign(bytes.begin(), bytes.end());
                (void)t.receiver->handle(d);
                answerDigest(t, rr.entry);
            }
            pumpPull(c, t);
            return;
        }
    }

    // ---- remote -> this computer: agent drag-out ---------------------------------------------------------

    static void dragOut(Core& c, ClientState& cl, std::uint64_t requestId, const v1::DragOutRequest& req) {
        auto& h = hub(c);
        SessionRt* s = c.sessionByKey(req.session_id());
        if (!s)
            return c.sendError(cl, requestId, Error{ErrorCode::NotFound, "unknown session"});
        if (c.shieldActive())
            return c.sendError(cl, requestId,
                               Error{ErrorCode::PermissionDenied,
                                     "File transfers are blocked while the shield is up or this computer is locked"});
        if (!s->agent || s->agent->protocolVersion() < 4 || !s->agent->capabilities().dragOut) {
            const bool rdp = s->profile.protocol() == v1::PROTOCOL_RDP;
            return c.sendError(cl, requestId,
                               Error{ErrorCode::Unsupported,
                                     rdp ? "Drag out of RDP windows is not supported: copy the files there and accept "
                                           "them from the transfers tray"
                                         : "Drag out needs a RemoteWM agent with protocol v4 on the endpoint"});
        }
        if (!h.drops)
            return c.sendError(cl, requestId, Error{ErrorCode::Unavailable, "no staging directory: " + h.dropsError});
        const Decision d = decide(c, s->endpointKey, {}, nullptr);
        if (d.v == Verdict::Refuse)
            return c.sendError(cl, requestId, Error{ErrorCode::PermissionDenied, d.text});
        auto r = s->agent->dragOut(req.window_id(), seamless::Point{req.x(), req.y()}, req.buttons() & 7u);
        if (!r)
            return c.sendError(cl, requestId, r.error());
        // The agent owns the held button from now on (drag_out_end releases it over its catch window): core must
        // not believe it is still down, or the next press would be swallowed as "no change".
        s->agentButtons &= ~(req.buttons() & 7u);
        h.dragOuts[{s->key, *r}] = {
            cl.serial, requestId, s->key, req.window_id(), c.uptime_.elapsed() + kDragOutTimeoutMs, req.buttons() & 7u};
        c.count("transfer_drag_outs");
    }

    static void onDragSource(Core& c, SessionRt& s, const seamless::DragSource& src) {
        auto& h = hub(c);
        auto pit = h.dragOuts.find({s.key, src.req});
        if (pit == h.dragOuts.end())
            return;
        const auto pending = pit->second;
        h.dragOuts.erase(pit);
        ClientState* cl = c.clientBySerial(pending.clientSerial);
        auto id = transfer::TransferId::parse(src.transfer);
        if (!id) {
            if (cl)
                c.sendError(*cl, pending.requestId, Error{ErrorCode::ProtocolError, "bad transfer id from the agent"});
            return;
        }
        TransferRt& t = create(c, TransferRt::Kind::AgentDragOut, v1::TRANSFER_DIRECTION_FROM_REMOTE, *id);
        t.sourceSession = s.key;
        t.sourceEndpoint = s.endpointKey;
        t.t.set_mechanism("agent_drag_out");
        fillParty(c, t.t.mutable_source(), s.endpointKey, s.key, pending.window);
        fillParty(c, t.t.mutable_target(), {}, {}, 0);
        t.t.set_file_count(static_cast<std::uint32_t>(std::min<std::uint64_t>(src.files, 1u << 30)));
        t.t.set_total_bytes(src.bytes);
        const Decision d = decide(c, s.endpointKey, {}, nullptr);
        if (d.v == Verdict::Confirm) {
            t.t.set_confirmation_text("Copy " + countText(t.t.file_count(), 0) + " (" + humanBytes(src.bytes) +
                                      ") from " + t.t.source().name() + " (" + t.t.source().zone() +
                                      ") to this computer (" + t.t.target().zone() + ")?");
            askConfirmation(c, t);
        } else {
            beginDragOutPull(c, t);
        }
        if (cl) {
            v1::Response r;
            r.set_request_id(pending.requestId);
            *r.mutable_transfer()->mutable_transfer() = t.t;
            c.sendResponse(*cl, std::move(r));
        }
    }

    static void beginDragOutPull(Core& c, TransferRt& t) {
        SessionRt* s = c.sessionByKey(t.sourceSession);
        if (!s || !s->agent)
            return finish(c, t, v1::TRANSFER_STATE_FAILED, "disconnected", "The endpoint's agent is not connected");
        auditStart(c, t);
        auto st = s->agent->pullTransfer(t.wire, hub(c).drops);
        if (!st)
            return finish(c, t, v1::TRANSFER_STATE_FAILED, "pull_failed",
                          "The files could not be requested: " + st.error().message);
        setState(c, t, v1::TRANSFER_STATE_PREPARING, "Waiting for the file list from " + t.t.source().name());
    }

    static Status endDragOut(Core& c, TransferRt& t, bool dropped) {
        if (t.kind != TransferRt::Kind::AgentDragOut)
            return fail(ErrorCode::InvalidArgument, "not a drag-out");
        SessionRt* s = c.sessionByKey(t.sourceSession);
        if (!t.dragEnded && s && s->agent)
            (void)s->agent->endDragOut(t.wire, dropped);
        t.dragEnded = true;
        // Dropped onto another remote window of this shell: the local copy only feeds the relay.
        if (dropped && !t.dependents.empty())
            t.relayOnly = true;
        else if (dropped && t.t.state() == v1::TRANSFER_STATE_COMPLETE)
            c.notify("info",
                     "Received " + countText(t.t.file_count(), t.t.directory_count()) + " (" +
                         humanBytes(t.t.total_bytes()) + ") from " + t.t.source().name(),
                     t.sourceEndpoint);
        if (!dropped && t.dependents.empty() && !t.finished() &&
            t.t.state() != v1::TRANSFER_STATE_AWAITING_CONFIRMATION) {
            if (s && s->agent)
                (void)s->agent->cancelTransfer(t.wire);
            if (t.receiver)
                t.receiver->discard();
            t.t.clear_local_paths();
            finish(c, t, v1::TRANSFER_STATE_CANCELLED, "cancelled", "The drag was cancelled");
        }
        return {};
    }

    // ---- agent events ------------------------------------------------------------------------------------

    static bool agentEvent(Core& c, SessionRt& s, const seamless::AgentClientEvent& ev) {
        if (const auto* ds = std::get_if<seamless::DragSourceReady>(&ev)) {
            onDragSource(c, s, ds->source);
            return true;
        }
        if (const auto* st = std::get_if<seamless::TransferStarted>(&ev)) {
            TransferRt* t = byWire(c, st->id, s.key);
            if (!t)
                return true;
            if (st->direction == seamless::TransferDirection::FromAgent) {
                t->receiver = st->receiver;
                t->manifest = st->manifest;
                summarise(*t);
                if (t->receiver) {
                    t->t.set_staging_dir(t->receiver->filesPath());
                    t->t.clear_local_paths();
                    for (const auto& p : t->receiver->topLevelPaths())
                        t->t.add_local_paths(p);
                }
                setState(c, *t, v1::TRANSFER_STATE_TRANSFERRING, "Copying from " + t->t.source().name());
                // Relay targets waiting for this source's receiver.
                const auto deps = t->dependents;
                for (const auto& k : deps)
                    if (auto* d = byKey(c, k); d && d->waitReceiver && t->receiver && !d->finished()) {
                        d->waitReceiver = false;
                        d->source = std::make_shared<RelaySource>(t->receiver);
                        if (!d->held)
                            begin(c, *d);
                    }
            }
            return true;
        }
        if (const auto* pg = std::get_if<seamless::TransferProgressed>(&ev)) {
            TransferRt* t = byWire(c, pg->id, s.key);
            if (!t)
                return true;
            progress(c, *t, pg->progress.bytesReceived, pg->progress.filesComplete);
            return true;
        }
        if (const auto* fin = std::get_if<seamless::TransferFinished>(&ev)) {
            TransferRt* t = byWire(c, fin->id, s.key);
            if (!t)
                return true;
            if (!fin->ok) {
                if (t->kind == TransferRt::Kind::AgentDragOut && t->receiver)
                    t->receiver->discard();
                finish(c, *t, fin->error == "cancelled" ? v1::TRANSFER_STATE_CANCELLED : v1::TRANSFER_STATE_FAILED,
                       fin->error, reasonText(fin->error));
                return true;
            }
            t->hydrated = true;
            if (t->speculative && !t->dropWanted)
                return true;  // prefetched ahead of a drop that may never come
            if (fin->direction == seamless::TransferDirection::FromAgent) {
                if (!fin->stagedPath.empty())
                    t->t.set_staging_dir(fin->stagedPath);
                finish(c, *t, v1::TRANSFER_STATE_COMPLETE, {}, {});
            } else if (!t->dropWanted || t->dropDone) {
                finish(c, *t, v1::TRANSFER_STATE_COMPLETE, {}, {});
            } else {
                progress(c, *t, t->t.total_bytes(), t->t.file_count());
                setState(c, *t, t->t.state(), "Copied — dropping");
            }
            return true;
        }
        if (const auto* done = std::get_if<seamless::RequestCompleted>(&ev)) {
            const auto req = done->result.req;
            // drag_out answered with an error (ok answers follow drag_source).
            auto& h = hub(c);
            if (auto pit = h.dragOuts.find({s.key, req}); pit != h.dragOuts.end()) {
                const auto pending = pit->second;
                h.dragOuts.erase(pit);
                // No drag left the window: the button is the user's again (their release goes to the window).
                s.agentButtons |= pending.buttons;
                s.agentPointerWindow = pending.window;
                if (ClientState* cl = c.clientBySerial(pending.clientSerial))
                    c.sendError(*cl, pending.requestId,
                                Error{done->result.error == "no_drag" ? ErrorCode::NotFound : ErrorCode::Unavailable,
                                      reasonText(cleanText(done->result.error, 64))});
                return true;
            }
            for (auto& [k, tp] : h.items) {
                TransferRt& t = *tp;
                if (t.dropReq != req || t.targetSession != s.key || t.finished())
                    continue;
                t.dropReq = 0;
                if (!done->result.ok) {
                    const std::string e = cleanText(done->result.error, 64);
                    if (s.agent)
                        (void)s.agent->cancelTransfer(t.wire);
                    finish(c, t, v1::TRANSFER_STATE_FAILED, e.empty() ? "drop_failed" : e, reasonText(e));
                    return true;
                }
                t.dropDone = true;
                if (t.hydrated)
                    finish(c, t, v1::TRANSFER_STATE_COMPLETE, {}, {});
                else
                    setState(c, t, v1::TRANSFER_STATE_AVAILABLE,
                             t.t.lazy() ? "Available — copying in the background" : "Dropped");
                return true;
            }
            return false;
        }
        return false;
    }

    // ---- worker events (RDP) ----------------------------------------------------------------------------

    static void onFileStatus(Core& c, SessionRt& s, const v1::FileClipboardStatus& st) {
        TransferRt* t = byKey(c, st.transfer_id());
        if (!t || t->targetSession != s.key || t->finished())
            return;
        t->t.set_remote_reads(st.reads());
        switch (st.state()) {
            case v1::FILE_CLIPBOARD_STATE_ANNOUNCED:
                if (!t->t.auto_paste() || !t->dropWanted) {
                    t->dropDone = true;
                    setState(c, *t, v1::TRANSFER_STATE_AVAILABLE,
                             "On the clipboard of " + t->t.target().name() + " — paste with Ctrl+V");
                } else {
                    setState(c, *t, v1::TRANSFER_STATE_TRANSFERRING, "Pasting…");
                }
                break;
            case v1::FILE_CLIPBOARD_STATE_PASTED: {
                t->dropDone = true;
                std::string app = t->t.target().window_title();
                setState(
                    c, *t, v1::TRANSFER_STATE_AVAILABLE,
                    app.empty() ? std::string("Pasted — the endpoint is reading the files") : "Pasted into " + app);
                break;
            }
            case v1::FILE_CLIPBOARD_STATE_SERVING:
                progress(c, *t, std::min(st.bytes_served(), t->t.total_bytes()),
                         std::min(st.files_touched(), t->t.file_count()));
                if (st.files_touched() >= t->t.file_count() && st.bytes_served() >= t->t.total_bytes()) {
                    t->hydrated = true;
                    finish(c, *t, v1::TRANSFER_STATE_COMPLETE, {}, {});
                }
                break;
            case v1::FILE_CLIPBOARD_STATE_REPLACED:
                if (st.files_touched() >= t->t.file_count())
                    finish(c, *t, v1::TRANSFER_STATE_COMPLETE, {}, {});
                else
                    finish(c, *t, v1::TRANSFER_STATE_CANCELLED, "replaced", reasonText("replaced"));
                break;
            case v1::FILE_CLIPBOARD_STATE_FAILED:
                finish(c, *t, v1::TRANSFER_STATE_FAILED, cleanText(st.error(), 64),
                       reasonText(cleanText(st.error(), 64)));
                break;
            default:
                break;
        }
    }

    // ---- housekeeping ------------------------------------------------------------------------------------

    static void tick(Core& c) {
        auto& h = hub(c);
        const qint64 now = c.uptime_.elapsed();
        std::vector<std::string> keys;
        for (auto& [k, t] : h.items)
            keys.push_back(k);
        for (const auto& k : keys) {
            TransferRt* t = byKey(c, k);
            if (!t || t->finished())
                continue;
            if (t->t.state() == v1::TRANSFER_STATE_AWAITING_CONFIRMATION && now > t->confirmDeadlineMs)
                finish(c, *t, v1::TRANSFER_STATE_REFUSED, "confirmation_timeout", "Not confirmed in time");
            else if (t->pull && t->receiver)
                pumpPull(c, *t);
            else if (t->receiver && t->kind == TransferRt::Kind::AgentDragOut) {
                const auto pr = t->receiver->progress();
                progress(c, *t, pr.bytesReceived, pr.filesComplete);
            }
            // An agent connection that stays down: AgentClient would resume after a reconnect, but the user is
            // told (and the transfer ends) when it does not come back in time.
            if (t && !t->finished() && (t->viaAgent || t->kind == TransferRt::Kind::AgentDragOut) &&
                t->t.state() != v1::TRANSFER_STATE_AWAITING_CONFIRMATION) {
                SessionRt* s = c.sessionByKey(
                    t->t.direction() == v1::TRANSFER_DIRECTION_FROM_REMOTE ? t->sourceSession : t->targetSession);
                const bool up = s && s->agent && s->agent->state() == seamless::AgentConnectionState::Connected;
                if (up)
                    t->linkDownSinceMs = 0;
                else if (t->linkDownSinceMs == 0)
                    t->linkDownSinceMs = now;
                else if (now - t->linkDownSinceMs > kAgentGraceMs) {
                    if (s && s->agent)
                        (void)s->agent->cancelTransfer(t->wire);
                    if (t->receiver && t->kind == TransferRt::Kind::AgentDragOut)
                        t->receiver->discard();
                    finish(c, *t, v1::TRANSFER_STATE_FAILED, "disconnected", reasonText("disconnected"));
                    continue;
                }
            }
            if (t && !t->finished() && t->rateAtMs && now - t->rateAtMs > 1500 && t->t.rate_bytes_per_s()) {
                t->rate *= 0.5;  // stalled: let the rate decay so the ETA does not lie
                t->t.set_rate_bytes_per_s(static_cast<std::uint64_t>(t->rate));
                t->t.set_eta_ms(-1);
                publish(c, *t, false);
            }
        }
        for (auto it = h.dragOuts.begin(); it != h.dragOuts.end();) {
            if (now > it->second.deadlineMs) {
                if (ClientState* cl = c.clientBySerial(it->second.clientSerial))
                    c.sendError(*cl, it->second.requestId,
                                Error{ErrorCode::Timeout, "the endpoint did not report a drag"});
                it = h.dragOuts.erase(it);
            } else {
                ++it;
            }
        }
        if (h.drops && (h.lastCleanupMs < 0 || now - h.lastCleanupMs > kCleanupIntervalMs)) {
            h.lastCleanupMs = now;
            std::set<transfer::TransferId> keep;
            for (auto& [k, t] : h.items) {
                keep.insert(t->id);
                keep.insert(t->wire);
            }
            const auto removed = h.drops->cleanup(std::chrono::seconds(std::max(60, c.options_.dropsMaxAgeS)), keep);
            if (removed)
                log::info(kLog, "transfer.staging_cleanup", {{"removed", removed}});
        }
    }
};

// ------------------------------------------------------------------------------------------- Core entry points

void Core::describeTransferRoutes(const SessionRt& s, v1::Session& out) {
    out.set_can_drag_out(s.agent && s.agent->protocolVersion() >= 4 && s.agent->capabilities().dragOut);
    std::string reason;
    const auto route = TransferOps::routeOf(s, &reason);
    out.set_file_drop_route(route == TransferOps::Route::Agent ? "agent"
                            : route == TransferOps::Route::Rdp ? "rdp_clipboard"
                                                               : "none");
}

void Core::initTransfers() {
    transfers_ = std::make_shared<TransferHub>();
    QString dir = options_.dropsDir;
#ifdef _WIN32
    if (dir.isEmpty())
        dir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
              QStringLiteral("/RemoteWM/cache/drops");
#endif
    if (dir.isEmpty()) {
        const QByteArray xdg = qgetenv("XDG_CACHE_HOME");
        dir = (xdg.isEmpty() ? QDir::homePath() + "/.cache" : QString::fromLocal8Bit(xdg)) + "/remotewm/drops";
    }
    if (auto root = transfer::StagingRoot::open(dir.toStdString()))
        transfers_->drops = *root;
    else {
        transfers_->dropsError = root.error().message;
        log::warn(kLog, "transfer.staging_unavailable", {{"dir", dir.toStdString()}, {"reason", root.error().message}});
    }
    transfers_->timer = new QTimer(this);
    connect(transfers_->timer, &QTimer::timeout, this, [this] {
        if (!stopped_ && transfers_)
            TransferOps::tick(*this);
    });
    transfers_->timer->start(kTickMs);
}

void Core::stopTransfers() {
    if (!transfers_)
        return;
    if (transfers_->timer)
        transfers_->timer->stop();
    for (auto& [k, t] : transfers_->items) {
        if (t->finished())
            continue;
        t->rdpFds.clear();
        if (t->source)
            t->source->close();
        if (t->pull && t->receiver)
            t->receiver->cancel(transfer::reason::kUser);
    }
}

bool Core::handleTransferRequest(ClientState& c, std::uint64_t id, const v1::ClientToCore& msg) {
    using R = v1::ClientToCore;
    if (!transfers_)
        return false;
    auto reply = [&](const TransferRt& t) {
        v1::Response r;
        r.set_request_id(id);
        *r.mutable_transfer()->mutable_transfer() = t.t;
        sendResponse(c, std::move(r));
        return true;
    };
    auto err = [&](const Error& e) {
        sendError(c, id, e);
        return true;
    };
    switch (msg.request_case()) {
        case R::kStartTransfer: {
            auto t = TransferOps::start(*this, msg.start_transfer());
            if (!t)
                return err(t.error());
            return reply(**t);
        }
        case R::kCancelTransfer: {
            auto* t = TransferOps::byKey(*this, msg.cancel_transfer().transfer_id());
            if (!t)
                return err(Error{ErrorCode::NotFound, "unknown transfer"});
            (void)TransferOps::cancel(*this, *t, "user");
            return reply(*t);
        }
        case R::kConfirmTransfer: {
            auto* t = TransferOps::byKey(*this, msg.confirm_transfer().transfer_id());
            if (!t)
                return err(Error{ErrorCode::NotFound, "unknown transfer"});
            if (auto st = TransferOps::confirm(*this, *t, msg.confirm_transfer().allow()); !st)
                return err(st.error());
            return reply(*t);
        }
        case R::kListTransfers: {
            v1::Response r;
            r.set_request_id(id);
            auto* out = r.mutable_list_transfers();
            for (auto& [k, t] : transfers_->items)
                if (msg.list_transfers().include_finished() || !t->finished())
                    *out->add_transfers() = t->t;
            std::sort(
                out->mutable_transfers()->begin(), out->mutable_transfers()->end(),
                [](const v1::Transfer& a, const v1::Transfer& b) { return a.created_unix_ms() < b.created_unix_ms(); });
            sendResponse(c, std::move(r));
            return true;
        }
        case R::kDragOut:
            TransferOps::dragOut(*this, c, id, msg.drag_out());
            return true;
        case R::kEndDragOut: {
            auto* t = TransferOps::byKey(*this, msg.end_drag_out().transfer_id());
            if (!t)
                return err(Error{ErrorCode::NotFound, "unknown transfer"});
            if (auto st = TransferOps::endDragOut(*this, *t, msg.end_drag_out().dropped()); !st)
                return err(st.error());
            return reply(*t);
        }
        default:
            return false;
    }
}

bool Core::agentTransferEvent(SessionRt& s, const void* agentClientEvent) {
    if (!transfers_)
        return false;
    return TransferOps::agentEvent(*this, s, *static_cast<const seamless::AgentClientEvent*>(agentClientEvent));
}

void Core::onWorkerFileMessage(SessionRt& s, const v1::WorkerToCore& msg) {
    if (!transfers_)
        return;
    switch (msg.event_case()) {
        case v1::WorkerToCore::kFileClipboardStatus:
            TransferOps::onFileStatus(*this, s, msg.file_clipboard_status());
            break;
        case v1::WorkerToCore::kRemoteFileList:
            if (msg.remote_file_list().entries_size() > 10000)
                break;
            TransferOps::onRemoteFileList(*this, s, msg.remote_file_list());
            break;
        case v1::WorkerToCore::kRemoteFileData:
            TransferOps::onRemoteFileData(*this, s, msg.remote_file_data());
            break;
        default:
            break;
    }
}

void Core::transfersSessionGone(SessionRt& s, bool agentOnly, const std::string& why) {
    if (!transfers_)
        return;
    std::vector<std::string> keys;
    for (auto& [k, t] : transfers_->items)
        keys.push_back(k);
    for (const auto& k : keys) {
        TransferRt* t = TransferOps::byKey(*this, k);
        if (!t || t->finished())
            continue;
        // Which link of this transfer runs over the session that went away?
        bool hit = false;
        if (t->targetSession == s.key)
            hit = agentOnly == t->viaAgent;
        if (t->sourceSession == s.key)
            hit = hit || (agentOnly == (t->kind == TransferRt::Kind::AgentDragOut));
        if (t->kind == TransferRt::Kind::Relay && t->sourceSession == s.key)
            hit = false;  // the source transfer fails itself
        if (!hit)
            continue;
        if (t->t.state() == v1::TRANSFER_STATE_OFFERED) {
            t->t.set_state_detail("The endpoint disconnected");
            TransferOps::finish(*this, *t, v1::TRANSFER_STATE_CANCELLED, "disconnected", "The endpoint disconnected");
            continue;
        }
        if (t->receiver && t->pull)
            t->receiver->setConnected(false);
        if (t->receiver && t->kind == TransferRt::Kind::RdpIn)
            t->receiver->discard();
        TransferOps::finish(*this, *t, v1::TRANSFER_STATE_FAILED, "disconnected",
                            reasonText("disconnected") + (why.empty() ? "" : " (" + why + ")"));
    }
    if (!agentOnly)
        transfers_->rdpOffered.erase(s.key);
    for (auto it = transfers_->dragOuts.begin(); it != transfers_->dragOuts.end();) {
        if (it->second.sessionKey == s.key && agentOnly) {
            if (ClientState* cl = clientBySerial(it->second.clientSerial))
                sendError(*cl, it->second.requestId,
                          Error{ErrorCode::Unavailable, "the endpoint's agent disconnected"});
            it = transfers_->dragOuts.erase(it);
        } else {
            ++it;
        }
    }
}

// Shield / controller lock: nothing new starts (decide() refuses); what waits for the user or only hovers
// ends now, and the RDP clipboard offers stop being served. Agent transfers already dropped keep hydrating
// (the target application holds the files; ADR 0012 "always hydrate to completion").
void Core::transfersShieldChanged() {
    if (!transfers_ || !shieldActive())
        return;
    std::vector<std::string> keys;
    for (auto& [k, t] : transfers_->items)
        keys.push_back(k);
    for (const auto& k : keys) {
        TransferRt* t = TransferOps::byKey(*this, k);
        if (!t || t->finished())
            continue;
        const auto st = t->t.state();
        if (st == v1::TRANSFER_STATE_SPECULATIVE || st == v1::TRANSFER_STATE_AWAITING_CONFIRMATION ||
            st == v1::TRANSFER_STATE_OFFERED || st == v1::TRANSFER_STATE_PREPARING ||
            t->kind == TransferRt::Kind::RdpPaste) {
            (void)TransferOps::cancel(*this, *t, "shield");
            t->t.set_error("refused_shield");
            t->t.set_error_text("Stopped: the shield went up or this computer was locked");
            TransferOps::publish(*this, *t);
        }
    }
}

}  // namespace remotewm::core
