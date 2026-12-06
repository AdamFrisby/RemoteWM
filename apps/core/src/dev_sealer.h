// INSECURE vault-key sealer for tests and demos only (--vault-sealer=insecure-dev-file):
// the vault key is stored unprotected in a 0600 file next to the vault. Never the default.
#pragma once
#include <filesystem>

#include "remotewm/vault/key_sealer.h"

namespace remotewm::core {

class InsecureDevFileSealer final : public vault::IKeySealer {
public:
    explicit InsecureDevFileSealer(std::filesystem::path file) : file_(std::move(file)) {}
    std::string_view name() const noexcept override { return "insecure-dev-file"; }
    Status seal(const vault::SecureBuffer& vaultKey) override;
    Result<vault::SecureBuffer> unseal() override;
    Status erase() override;

private:
    std::filesystem::path file_;
};

}  // namespace remotewm::core
