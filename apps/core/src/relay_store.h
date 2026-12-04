// Persistence for relay/companion enrolment (design §18.3, §31.2): this controller's relay
// identity (self-signed certificate + private key) and, per enrolled relay, its address and
// pinned certificate fingerprint. Behind a small interface so the richer store helper being
// added to rws::companion_client can replace the file implementation.
#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "rws/base/ids.h"
#include "rws/base/result.h"
#include "rws/companion_client/client.h"

namespace rws::core {

struct RelayRecord {
    RelayId id;
    std::string name;               // unique, user-chosen
    std::string host;
    std::uint16_t port = companion_client::kDefaultPort;
    std::string pin;                // lowercase hex SHA-256 of the companion certificate
    std::string companionId;
    std::string companionName;
    std::vector<std::string> scopes;
    std::int64_t enrolledUnixMs = 0;
    std::string address() const { return host + ":" + std::to_string(port); }
};

class IRelayStore {
public:
    virtual ~IRelayStore() = default;
    // The controller identity; created (and persisted) on first use when `create` is true.
    // NotFound when absent and `create` is false. The private key never leaves this store
    // except inside the returned Identity handed to rws::companion_client.
    virtual Result<companion_client::Identity> identity(bool create, std::string_view controllerName) = 0;
    virtual std::vector<RelayRecord> list() const = 0;
    virtual Status put(const RelayRecord& record) = 0;   // insert or replace by id
    virtual Status remove(const RelayId& id) = 0;
};

// Files under `dir` (0700): controller-cert.pem, controller-key.pem, relays.json — all 0600,
// written atomically, refused when group/other readable.
std::unique_ptr<IRelayStore> makeFileRelayStore(std::filesystem::path dir);

// "host", "host:port", "[v6]:port" -> host + port (default companion port).
Result<std::pair<std::string, std::uint16_t>> parseRelayAddress(std::string_view text);

}  // namespace rws::core
