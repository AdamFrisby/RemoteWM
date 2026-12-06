// Linux Secret Service adapter (design §15.2 item 2, Epic 1.4, AUTH-002).
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "remotewm/vault/key_sealer.h"
#include "remotewm/vault/record_crypto.h"

#ifdef REMOTEWM_VAULT_HAVE_LIBSECRET
#include <libsecret/secret.h>
#include <sodium.h>
#include <unistd.h>
#endif

namespace remotewm::vault {

SecretServiceSealer::SecretServiceSealer(std::string vaultName) : vaultName_(std::move(vaultName)) {}

#ifndef REMOTEWM_VAULT_HAVE_LIBSECRET

Status SecretServiceSealer::probe() {
    return fail(ErrorCode::Unsupported, "built without libsecret");
}
Status SecretServiceSealer::seal(const SecureBuffer&) {
    return probe();
}
Result<SecureBuffer> SecretServiceSealer::unseal() {
    return std::unexpected(probe().error());
}
Status SecretServiceSealer::erase() {
    return probe();
}

#else

namespace {
constexpr const char* kApplication = "remotewm";
// Keyring items written before the RemoteWM rename: read once, re-stored under the current schema, then cleared.
constexpr const char* kLegacyApplication = "rws";

SecretSchema makeSchema(const char* name) {
    SecretSchema v{};
    v.name = name;
    v.flags = SECRET_SCHEMA_NONE;
    v.attributes[0] = {"application", SECRET_SCHEMA_ATTRIBUTE_STRING};
    v.attributes[1] = {"vault", SECRET_SCHEMA_ATTRIBUTE_STRING};
    return v;
}
const SecretSchema* schema() {
    static const SecretSchema s = makeSchema("io.remotewm.VaultKey");
    return &s;
}
const SecretSchema* legacySchema() {
    static const SecretSchema s = makeSchema("io.rws.VaultKey");
    return &s;
}

// GError messages come from the local keyring daemon, never contain the secret.
Error takeError(GError* err, ErrorCode fallback, const char* what) {
    Error e{fallback, what};
    if (err) {
        e.message += ": ";
        e.message += err->message ? err->message : "unknown";
        if (err->domain == SECRET_ERROR && err->code == SECRET_ERROR_IS_LOCKED)
            e.code = ErrorCode::Locked;
        g_error_free(err);
    }
    return e;
}

// Hex text from the keyring -> key bytes in secure memory. Frees (wipes) `hex`.
Result<SecureBuffer> decodeHexKey(gchar* hex) {
    auto key = SecureBuffer::allocate(kVaultKeyBytes);
    Result<SecureBuffer> out = fail(ErrorCode::ProtocolError, "vault key in keyring malformed");
    std::size_t binLen = 0;
    if (key && std::strlen(hex) == kVaultKeyBytes * 2 &&
        sodium_hex2bin(key->data(), key->size(), hex, kVaultKeyBytes * 2, nullptr, &binLen, nullptr) == 0 &&
        binLen == kVaultKeyBytes) {
        out = std::move(*key);
    }
    secret_password_free(hex);  // wipes
    return out;
}

bool sessionBusPlausible() {
    if (const char* a = std::getenv("DBUS_SESSION_BUS_ADDRESS"); a && *a)
        return true;
    if (const char* r = std::getenv("XDG_RUNTIME_DIR"); r && *r) {
        return ::access((std::string(r) + "/bus").c_str(), F_OK) == 0;
    }
    return false;
}
}  // namespace

Status SecretServiceSealer::probe() {
    // Avoid libdbus/gio X11 autolaunch attempts when there is plainly no session bus.
    if (!sessionBusPlausible())
        return fail(ErrorCode::Unavailable, "no D-Bus session bus");
    GError* err = nullptr;
    SecretService* svc = secret_service_get_sync(SECRET_SERVICE_OPEN_SESSION, nullptr, &err);
    if (!svc)
        return std::unexpected(takeError(err, ErrorCode::Unavailable, "Secret Service not reachable"));
    g_object_unref(svc);
    return {};
}

Status SecretServiceSealer::seal(const SecureBuffer& vaultKey) {
    if (vaultKey.size() != kVaultKeyBytes)
        return fail(ErrorCode::InvalidArgument, "bad vault key size");
    if (auto st = probe(); !st)
        return st;
    // libsecret "passwords" are NUL-terminated text: hex-encode inside secure memory.
    auto hex = SecureBuffer::allocate(kVaultKeyBytes * 2 + 1);
    if (!hex)
        return std::unexpected(hex.error());
    sodium_bin2hex(reinterpret_cast<char*>(hex->data()), hex->size(), vaultKey.data(), vaultKey.size());
    GError* err = nullptr;
    const std::string label = "RemoteWM vault key (" + vaultName_ + ")";
    gboolean ok = secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT, label.c_str(),
                                             reinterpret_cast<const char*>(hex->data()), nullptr, &err, "application",
                                             kApplication, "vault", vaultName_.c_str(), nullptr);
    if (!ok)
        return std::unexpected(takeError(err, ErrorCode::Unavailable, "storing vault key in keyring failed"));
    return {};
}

Result<SecureBuffer> SecretServiceSealer::unseal() {
    if (auto st = probe(); !st)
        return std::unexpected(st.error());
    GError* err = nullptr;
    // Non-pageable variant keeps the looked-up value in libsecret's locked pool.
    gchar* hex = secret_password_lookup_nonpageable_sync(schema(), nullptr, &err, "application", kApplication, "vault",
                                                         vaultName_.c_str(), nullptr);
    if (err)
        return std::unexpected(takeError(err, ErrorCode::Unavailable, "keyring lookup failed"));
    if (hex)
        return decodeHexKey(hex);

    hex = secret_password_lookup_nonpageable_sync(legacySchema(), nullptr, &err, "application", kLegacyApplication,
                                                  "vault", vaultName_.c_str(), nullptr);
    if (err)
        return std::unexpected(takeError(err, ErrorCode::Unavailable, "keyring lookup failed"));
    if (!hex)
        return fail(ErrorCode::NotFound, "no vault key in keyring (or keyring locked)");
    auto key = decodeHexKey(hex);
    // Move the key to the current schema; the legacy item is cleared only once the new one is stored.
    if (key && seal(*key)) {
        secret_password_clear_sync(legacySchema(), nullptr, &err, "application", kLegacyApplication, "vault",
                                   vaultName_.c_str(), nullptr);
        if (err)
            g_error_free(err);
    }
    return key;
}

Status SecretServiceSealer::erase() {
    if (auto st = probe(); !st)
        return st;
    for (auto [s, app] : {std::pair{schema(), kApplication}, std::pair{legacySchema(), kLegacyApplication}}) {
        GError* err = nullptr;
        secret_password_clear_sync(s, nullptr, &err, "application", app, "vault", vaultName_.c_str(), nullptr);
        if (err)
            return std::unexpected(takeError(err, ErrorCode::Unavailable, "keyring clear failed"));
    }
    return {};
}

#endif

}  // namespace remotewm::vault
