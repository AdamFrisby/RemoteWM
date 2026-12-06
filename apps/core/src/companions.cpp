// Enrolled companions (design §18.3, §31.2): the controller identity and the pinned companions
// live in remotewm::companion_client::CompanionStore under <data-dir>/companion/. Core adds what the
// store does not know: the user's own name for a companion (the "relay name" of the relay
// commands) and the 16-byte id used by Endpoint.companion_id / WakeOnLanConfig.relay_id.
// Blocking companion calls (enrolment) run on network::AsyncRunner.
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSysInfo>
#include <charconv>

#include "core.h"
#include "persist.h"
#include "remotewm/base/log.h"
#include "remotewm/base/platform.h"
#include "remotewm/vault/atomic_file.h"
#include "remotewm/vault/secure_buffer.h"

namespace remotewm::core {
namespace {
const char* kLog = "core.companion";
const char* kAliasKey = "companion.aliases";
namespace fs = std::filesystem;

std::string controllerName() {
    const std::string host = QSysInfo::machineHostName().toStdString();
    return host.empty() ? "remotewm-controller" : "remotewm@" + host.substr(0, 48);
}

// The companion id is a UUID chosen by the companion; anything else is mapped to a stable
// 16-byte value so it can still be referenced from endpoints.
std::string idBytesOf(const std::string& companionId) {
    if (auto u = Uuid::parse(companionId))
        return u->toBytes();
    const QByteArray h = QCryptographicHash::hash(QByteArray::fromStdString(companionId), QCryptographicHash::Sha256);
    return std::string(h.constData(), 16);
}

Result<std::string> readPrivate(const fs::path& path, std::size_t max) {
    auto bytes = vault::readPrivateFile(path, max);
    if (!bytes)
        return std::unexpected(bytes.error());
    std::string out(bytes->begin(), bytes->end());
    vault::secureZero(bytes->data(), bytes->size());
    return out;
}
Status writePrivate(const fs::path& path, std::string_view text) {
    return vault::writeFileAtomic(
        path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

// One-time migration of the pre-CompanionStore layout (<data-dir>/relay/: controller-cert.pem,
// controller-key.pem, relays.json). Keeps the controller identity, so existing enrolments on
// the companions stay valid, and carries the pins and the user's relay names over.
std::map<std::string, std::string> migrateLegacyRelayDir(const fs::path& legacy, const fs::path& dir) {
    std::map<std::string, std::string> aliases;
    std::error_code ec;
    if (!fs::exists(legacy / "controller-key.pem", ec) || fs::exists(dir / "controller_key.pem", ec))
        return aliases;
    auto key = readPrivate(legacy / "controller-key.pem", 64 * 1024);
    auto cert = readPrivate(legacy / "controller-cert.pem", 64 * 1024);
    if (!key || !cert)
        return aliases;
    fs::create_directories(dir, ec);
    if (ec || !platform::restrictToCurrentUser(dir))
        return aliases;
    QJsonArray companions;
    if (auto text = readPrivate(legacy / "relays.json", 1 << 20)) {
        for (const auto& v :
             QJsonDocument::fromJson(QByteArray::fromStdString(*text)).object().value("relays").toArray()) {
            const auto o = v.toObject();
            const QString id = o.value("companion_id").toString();
            if (id.isEmpty() || o.value("pinned_fingerprint_sha256").toString().isEmpty())
                continue;
            companions.append(QJsonObject{
                {"companion_id", id},
                {"name", o.value("companion_name")},
                {"host", o.value("host")},
                {"port", o.value("port")},
                {"fingerprint", o.value("pinned_fingerprint_sha256")},
                {"scopes", o.value("scopes")},
                {"enrolled_at_unix_ms", QString::number(static_cast<qint64>(o.value("enrolled_unix_ms").toDouble()))}});
            aliases[id.toStdString()] = o.value("name").toString().toStdString();
        }
    }
    const QByteArray json = QJsonDocument(QJsonObject{{"companions", companions}}).toJson();
    if (!writePrivate(dir / "controller_key.pem", *key) || !writePrivate(dir / "controller_cert.pem", *cert) ||
        !writePrivate(dir / "companions.json",
                      std::string_view(json.constData(), static_cast<std::size_t>(json.size())))) {
        log::warn(kLog, "companion.legacy_migration_failed");
        return {};
    }
    vault::secureZero(key->data(), key->size());
    log::info(kLog, "companion.legacy_relay_store_migrated",
              {{"companions", static_cast<std::int64_t>(companions.size())}});
    return aliases;
}

// "host", "host:port", "[v6]:port" -> host + port (default companion port).
Result<std::pair<std::string, std::uint16_t>> parseAddress(std::string_view text) {
    std::string host(text);
    std::uint32_t port = companion_client::kDefaultPort;
    std::string_view portText;
    if (!text.empty() && text.front() == '[') {
        const auto close = text.find(']');
        if (close == std::string_view::npos)
            return fail(ErrorCode::InvalidArgument, "relay address: missing ']'");
        host = std::string(text.substr(1, close - 1));
        if (close + 1 < text.size()) {
            if (text[close + 1] != ':')
                return fail(ErrorCode::InvalidArgument, "relay address: expected ':port'");
            portText = text.substr(close + 2);
        }
    } else if (const auto colon = text.rfind(':'); colon != std::string_view::npos && text.find(':') == colon) {
        host = std::string(text.substr(0, colon));
        portText = text.substr(colon + 1);
    }
    if (!portText.empty() || (text.size() > host.size() && text.front() != '[')) {
        port = 0;
        auto [p, ec] = std::from_chars(portText.data(), portText.data() + portText.size(), port);
        if (ec != std::errc() || p != portText.data() + portText.size() || port == 0 || port > 65535)
            return fail(ErrorCode::InvalidArgument, "relay address: port must be 1-65535");
    }
    if (host.empty() || host.size() > 253)
        return fail(ErrorCode::InvalidArgument, "relay address: host is required");
    for (unsigned char c : host)
        if (c <= 0x20 || c == 0x7f || c == '/')
            return fail(ErrorCode::InvalidArgument, "relay address: invalid host");
    return std::pair{host, static_cast<std::uint16_t>(port)};
}
}  // namespace

void Core::openCompanionStore() {
    const fs::path base(dataDir_.toStdString());
    const auto migrated = migrateLegacyRelayDir(base / "relay", base / "companion");
    companions_ = std::make_unique<companion_client::CompanionStore>(base / "companion");
    if (auto st = companions_->open(controllerName()); !st) {
        companionsError_ = st.error().message;
        log::error(kLog, "companion.store_unavailable", {{"reason", companionsError_}});
        companions_.reset();
        return;
    }
    if (!migrated.empty()) {
        auto aliases = companionAliases();
        for (const auto& [id, name] : migrated)
            if (!name.empty())
                aliases[id] = name;
        saveCompanionAliases(aliases);
    }
}

std::map<std::string, std::string> Core::companionAliases() const {
    std::map<std::string, std::string> out;
    if (auto v = store_->settings.value(kAliasKey); v && *v) {
        const auto obj = QJsonDocument::fromJson(QByteArray::fromStdString(**v)).object();
        for (auto it = obj.begin(); it != obj.end(); ++it)
            out[it.key().toStdString()] = it.value().toString().toStdString();
    }
    return out;
}

void Core::saveCompanionAliases(const std::map<std::string, std::string>& aliases) {
    QJsonObject obj;
    for (const auto& [id, name] : aliases)
        obj[QString::fromStdString(id)] = QString::fromStdString(name);
    (void)store_->settings.set(kAliasKey, QJsonDocument(obj).toJson(QJsonDocument::Compact).toStdString());
}

std::vector<CompanionView> Core::companionViews() const {
    std::vector<CompanionView> out;
    if (!companions_)
        return out;
    auto all = companions_->companions();
    if (!all) {
        log::warn(kLog, "companion.store_read_failed", {{"reason", all.error().message}});
        return out;
    }
    const auto aliases = companionAliases();
    for (auto& r : *all) {
        CompanionView v;
        auto a = aliases.find(r.companionId);
        v.name = a != aliases.end() && !a->second.empty() ? a->second : (r.name.empty() ? r.companionId : r.name);
        v.idBytes = idBytesOf(r.companionId);
        v.record = std::move(r);
        out.push_back(std::move(v));
    }
    return out;
}

std::optional<CompanionView> Core::companionById(const std::string& idBytes) const {
    if (idBytes.empty())
        return std::nullopt;
    for (auto& v : companionViews())
        if (v.idBytes == idBytes)
            return v;
    return std::nullopt;
}

// The companion that runs ON the endpoint (Endpoint.companion_id): projection and seamless
// go through it. A wake relay (WakeOnLanConfig.relay_id) is a different machine and never implied.
std::optional<CompanionView> Core::companionForEndpoint(const std::string& endpointKey) const {
    auto it = endpoints_.find(endpointKey);
    if (it == endpoints_.end())
        return std::nullopt;
    return companionById(it->second.companion_id());
}

std::optional<CompanionView> Core::resolveCompanion(const std::string& ref) const {
    const auto all = companionViews();
    for (const auto& v : all)
        if (v.name == ref || v.record.companionId == ref)
            return v;
    std::optional<CompanionView> found;
    for (const auto& v : all) {
        if (v.record.name != ref && v.record.address.host != ref &&
            v.record.address.host + ":" + std::to_string(v.record.address.port) != ref)
            continue;
        if (found)
            return std::nullopt;  // ambiguous
        found = v;
    }
    return found;
}

companion_client::Client Core::companionClient(const CompanionView& v, int timeoutMs) const {
    companion_client::CompanionAddress addr = v.record.address;
    addr.timeout = std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : options_.relayTimeoutMs);
    return companion_client::Client(addr, companions_->identity(), v.record.fingerprint);
}

v1::RelayInfo Core::toProto(const CompanionView& v) {
    v1::RelayInfo out;
    out.set_id(v.idBytes);
    out.set_name(v.name);
    out.set_address(v.record.address.host + ":" + std::to_string(v.record.address.port));
    out.set_fingerprint_sha256(v.record.fingerprint);
    out.set_companion_id(v.record.companionId);
    out.set_companion_name(v.record.name);
    for (auto s : v.record.grantedScopes)
        out.add_scopes(companion_client::toString(s));
    out.set_enrolled_unix_ms(v.record.enrolledAtUnixMs);
    return out;
}

void Core::fillRelays(v1::ListRelaysResponse* out) const {
    for (const auto& v : companionViews())
        *out->add_relays() = toProto(v);
    if (companions_)
        out->set_controller_fingerprint_sha256(companions_->controllerFingerprint());
}

void Core::relayEnrol(ClientState& c, std::uint64_t requestId, const v1::RelayEnrolRequest& req) {
    auto failNow = [&](ErrorCode code, const std::string& msg) { sendError(c, requestId, Error{code, msg}); };
    if (!companions_)
        return failNow(ErrorCode::Unavailable, "companion store unavailable: " + companionsError_);
    if (req.name().size() > 64)
        return failNow(ErrorCode::InvalidArgument, "relay name too long (<= 64 bytes)");
    for (unsigned char ch : req.name())
        if (ch < 0x20 || ch == 0x7f)
            return failNow(ErrorCode::InvalidArgument, "relay name contains control characters");
    if (!req.code().sensitive() || req.code().secret().empty() || req.code().secret().size() > 256)
        return failNow(ErrorCode::InvalidArgument, "enrolment code must be supplied as a sensitive entry");
    if (req.scopes_size() > 16)
        return failNow(ErrorCode::InvalidArgument, "too many scopes");
    std::vector<std::string> expected;
    for (const auto& s : req.scopes()) {
        // "projection" is the companion's own shorthand (README): expand it the same way.
        if (s == "projection") {
            for (const char* x : {"vdesktop.enumerate", "vdesktop.project", "voutput.manage"})
                expected.emplace_back(x);
        } else if (!companion_client::scopeFromString(s)) {
            return failNow(ErrorCode::InvalidArgument, "unknown scope '" + s.substr(0, 32) + "'");
        } else {
            expected.push_back(s);
        }
    }
    auto addr = parseAddress(req.address());
    if (!addr)
        return failNow(addr.error().code, addr.error().message);

    struct Job {
        companion_client::CompanionAddress address;
        std::string code;
        Result<companion_client::CompanionRecord> result = fail(ErrorCode::Cancelled, "not run");
    };
    auto job = std::make_shared<Job>();
    job->address.host = addr->first;
    job->address.port = addr->second;
    job->address.timeout =
        std::chrono::milliseconds(req.timeout_ms() ? std::clamp<std::uint32_t>(req.timeout_ms(), 500, 60000)
                                                   : static_cast<std::uint32_t>(options_.relayTimeoutMs));
    job->code = req.code().secret();
    const std::uint64_t serial = c.serial;
    const std::string wantName = req.name();
    auto* store = companions_.get();
    auto st = runAsync(
        [job, store] {
            job->result = store->enrolAndStore(job->code, job->address);
            vault::secureZero(job->code.data(), job->code.size());
        },
        [this, job, wantName, expected, serial, requestId]() {
            auto* client = clientBySerial(serial);
            if (!job->result) {
                count("relay_enrol_failed");
                log::warn(kLog, "relay.enrol_failed",
                          {{"relay", wantName}, {"code", toString(job->result.error().code)}});
                if (client)
                    sendError(
                        *client, requestId,
                        Error{job->result.error().code, "relay enrolment failed: " + job->result.error().message});
                return;
            }
            const auto& rec = *job->result;
            // The user's name for it. A name that belonged to another companion moves here
            // (re-enrolment under the same name replaces the old record, as before).
            auto aliases = companionAliases();
            std::string name = wantName.empty() ? (rec.name.empty() ? rec.address.host : rec.name) : wantName;
            for (auto it = aliases.begin(); it != aliases.end();) {
                if (it->second == name && it->first != rec.companionId) {
                    if (!wantName.empty()) {
                        (void)companions_->remove(it->first);
                        it = aliases.erase(it);
                        continue;
                    }
                    name += "-" + rec.companionId.substr(0, 8);
                }
                ++it;
            }
            aliases[rec.companionId] = name;
            saveCompanionAliases(aliases);
            desktopCache_.clear();  // scopes may have changed
            count("relays_enrolled");
            audit(storage::AuditEventType::PolicyChange, "relay.enrolled", {}, {},
                  {{"relay", name}, {"fingerprint", rec.fingerprint}});
            log::info(kLog, "relay.enrolled", {{"relay", name}, {"scopes", rec.grantedScopes.size()}});
            for (const auto& [k, e] : endpoints_)
                if (e.companion_id() == idBytesOf(rec.companionId))
                    publishEndpoint(k);
            if (!client)
                return;
            v1::Response r;
            r.set_request_id(requestId);
            auto view = companionById(idBytesOf(rec.companionId));
            if (view)
                *r.mutable_relay_enrol()->mutable_relay() = toProto(*view);
            for (const auto& want : expected) {
                bool granted = false;
                for (auto s : rec.grantedScopes)
                    granted = granted || want == companion_client::toString(s);
                if (!granted)
                    r.mutable_relay_enrol()->add_missing_scopes(want);
            }
            sendResponse(*client, std::move(r));
        });
    if (!st)
        failNow(st.error().code, st.error().message);
}

Status Core::deleteRelay(const v1::DeleteRelayRequest& req) {
    if (!companions_)
        return fail(ErrorCode::Unavailable, "companion store unavailable: " + companionsError_);
    for (const auto& v : companionViews()) {
        const bool match =
            (!req.id().empty() && v.idBytes == req.id()) || (!req.name().empty() && v.name == req.name());
        if (!match)
            continue;
        // Projections and seamless tunnels through this companion end with the enrolment.
        std::vector<std::string> affected;
        for (const auto& [k, e] : endpoints_)
            if (e.companion_id() == v.idBytes)
                affected.push_back(k);
        for (const auto& k : affected)
            companionRemovedFromEndpoint(k);
        if (auto s = companions_->remove(v.record.companionId); !s)
            return s;
        auto aliases = companionAliases();
        aliases.erase(v.record.companionId);
        saveCompanionAliases(aliases);
        audit(storage::AuditEventType::PolicyChange, "relay.removed", {}, {}, {{"relay", v.name}});
        for (const auto& k : affected)
            publishEndpoint(k);
        return {};
    }
    return fail(ErrorCode::NotFound, "no such relay");
}

// The enrolled relay a wake profile names, by id or by address. `why` explains a miss.
std::optional<CompanionView> Core::relayFor(const v1::WakeOnLanConfig& w, std::string* why) const {
    const auto all = companionViews();
    for (const auto& v : all)
        if (!w.relay_id().empty() && v.idBytes == w.relay_id())
            return v;
    if (!w.relay_id().empty()) {
        *why = "the relay configured for this endpoint is no longer enrolled (see `remotewm relay list`)";
        return std::nullopt;
    }
    auto addr = parseAddress(w.relay_address());
    if (!addr) {
        *why = addr.error().message;
        return std::nullopt;
    }
    for (const auto& v : all)
        if (v.record.address.host == addr->first && v.record.address.port == addr->second)
            return v;
    *why = "relay " + w.relay_address() + " is not enrolled; run `remotewm relay enrol <name> " + w.relay_address() +
           " --code-stdin` first";
    return std::nullopt;
}

}  // namespace remotewm::core
