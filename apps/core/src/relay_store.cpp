#include "relay_store.h"

#include <charconv>
#include <span>

#include <sys/stat.h>

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "rws/vault/atomic_file.h"
#include "rws/vault/secure_buffer.h"

namespace rws::core {
namespace {

namespace fs = std::filesystem;

Status writePrivate(const fs::path& path, std::string_view text) {
    return vault::writeFileAtomic(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()),
                                                                      text.size()));
}

Result<std::string> readPrivate(const fs::path& path, std::size_t max) {
    auto bytes = vault::readPrivateFile(path, max);
    if (!bytes) return std::unexpected(bytes.error());
    std::string out(bytes->begin(), bytes->end());
    vault::secureZero(bytes->data(), bytes->size());
    return out;
}

class FileRelayStore final : public IRelayStore {
public:
    explicit FileRelayStore(fs::path dir) : dir_(std::move(dir)) { load(); }

    Result<companion_client::Identity> identity(bool create, std::string_view controllerName) override {
        std::error_code ec;
        const fs::path cert = dir_ / "controller-cert.pem", key = dir_ / "controller-key.pem";
        if (fs::exists(cert, ec) && fs::exists(key, ec)) {
            auto c = readPrivate(cert, 64 * 1024);
            if (!c) return std::unexpected(c.error());
            auto k = readPrivate(key, 64 * 1024);
            if (!k) return std::unexpected(k.error());
            return companion_client::Identity{std::move(*c), std::move(*k)};
        }
        if (!create) return fail(ErrorCode::NotFound, "this controller has no relay identity yet (enrol a relay first)");
        if (auto s = ensureDir(); !s) return std::unexpected(s.error());
        auto id = companion_client::generateIdentity(controllerName);
        if (!id) return std::unexpected(id.error());
        if (auto s = writePrivate(key, id->privateKeyPem); !s) return std::unexpected(s.error());
        if (auto s = writePrivate(cert, id->certificatePem); !s) return std::unexpected(s.error());
        return id;
    }

    std::vector<RelayRecord> list() const override { return records_; }

    Status put(const RelayRecord& record) override {
        if (record.id.isNil() || record.name.empty() || record.host.empty() || record.pin.empty())
            return fail(ErrorCode::InvalidArgument, "relay record incomplete");
        auto next = records_;
        bool replaced = false;
        for (auto& r : next)
            if (r.id == record.id) {
                r = record;
                replaced = true;
            }
        if (!replaced) next.push_back(record);
        if (auto s = save(next); !s) return s;
        records_ = std::move(next);
        return {};
    }

    Status remove(const RelayId& id) override {
        auto next = records_;
        const auto n = std::erase_if(next, [&](const RelayRecord& r) { return r.id == id; });
        if (n == 0) return fail(ErrorCode::NotFound, "no such relay");
        if (auto s = save(next); !s) return s;
        records_ = std::move(next);
        return {};
    }

private:
    Status ensureDir() {
        std::error_code ec;
        fs::create_directories(dir_, ec);
        if (ec) return fail(ErrorCode::IoError, "cannot create relay state directory: " + ec.message());
        if (::chmod(dir_.c_str(), 0700) != 0) return fail(ErrorCode::IoError, "cannot restrict relay state directory");
        return {};
    }

    void load() {
        std::error_code ec;
        if (!fs::exists(dir_ / "relays.json", ec)) return;
        auto text = readPrivate(dir_ / "relays.json", 1 << 20);
        if (!text) {
            loadError_ = text.error().message;
            return;
        }
        const auto doc = QJsonDocument::fromJson(QByteArray::fromStdString(*text));
        for (const auto& v : doc.object().value("relays").toArray()) {
            const auto o = v.toObject();
            RelayRecord r;
            if (auto id = RelayId::parse(o.value("id").toString().toStdString())) r.id = *id;
            r.name = o.value("name").toString().toStdString();
            r.host = o.value("host").toString().toStdString();
            r.port = static_cast<std::uint16_t>(o.value("port").toInt(companion_client::kDefaultPort));
            r.pin = o.value("pinned_fingerprint_sha256").toString().toStdString();
            r.companionId = o.value("companion_id").toString().toStdString();
            r.companionName = o.value("companion_name").toString().toStdString();
            for (const auto& s : o.value("scopes").toArray()) r.scopes.push_back(s.toString().toStdString());
            r.enrolledUnixMs = static_cast<std::int64_t>(o.value("enrolled_unix_ms").toDouble());
            if (!r.id.isNil() && !r.name.empty() && !r.host.empty() && !r.pin.empty()) records_.push_back(std::move(r));
        }
    }

    Status save(const std::vector<RelayRecord>& records) {
        if (auto s = ensureDir(); !s) return s;
        QJsonArray arr;
        for (const auto& r : records) {
            QJsonArray scopes;
            for (const auto& s : r.scopes) scopes.append(QString::fromStdString(s));
            arr.append(QJsonObject{{"id", QString::fromStdString(r.id.toString())},
                                   {"name", QString::fromStdString(r.name)},
                                   {"host", QString::fromStdString(r.host)},
                                   {"port", r.port},
                                   {"pinned_fingerprint_sha256", QString::fromStdString(r.pin)},
                                   {"companion_id", QString::fromStdString(r.companionId)},
                                   {"companion_name", QString::fromStdString(r.companionName)},
                                   {"scopes", scopes},
                                   {"enrolled_unix_ms", static_cast<double>(r.enrolledUnixMs)}});
        }
        const QByteArray json = QJsonDocument(QJsonObject{{"format", "rws-relays/1"}, {"relays", arr}}).toJson();
        return writePrivate(dir_ / "relays.json", std::string_view(json.constData(), static_cast<std::size_t>(json.size())));
    }

    fs::path dir_;
    std::vector<RelayRecord> records_;
    std::string loadError_;
};

}  // namespace

std::unique_ptr<IRelayStore> makeFileRelayStore(std::filesystem::path dir) {
    return std::make_unique<FileRelayStore>(std::move(dir));
}

Result<std::pair<std::string, std::uint16_t>> parseRelayAddress(std::string_view text) {
    std::string host(text);
    std::uint32_t port = companion_client::kDefaultPort;
    std::string_view portText;
    if (!text.empty() && text.front() == '[') {
        const auto close = text.find(']');
        if (close == std::string_view::npos) return fail(ErrorCode::InvalidArgument, "relay address: missing ']'");
        host = std::string(text.substr(1, close - 1));
        if (close + 1 < text.size()) {
            if (text[close + 1] != ':') return fail(ErrorCode::InvalidArgument, "relay address: expected ':port'");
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
    if (host.empty() || host.size() > 253) return fail(ErrorCode::InvalidArgument, "relay address: host is required");
    for (unsigned char c : host)
        if (c <= 0x20 || c == 0x7f || c == '/') return fail(ErrorCode::InvalidArgument, "relay address: invalid host");
    return std::pair{host, static_cast<std::uint16_t>(port)};
}

}  // namespace rws::core
