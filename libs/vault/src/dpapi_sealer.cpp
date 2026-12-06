// DPAPI vault-key sealer (ADR 0005, ADR 0016): CryptProtectData in the user scope with application entropy; the blob
// lives in a private file in the data directory. Windows only.
#include <windows.h>
// after windows.h
#include <dpapi.h>

#include <cstring>
#include <vector>

#include "remotewm/vault/atomic_file.h"
#include "remotewm/vault/key_sealer.h"
#include "remotewm/vault/record_crypto.h"

namespace remotewm::vault {
namespace {
constexpr char kEntropy[] = "RemoteWM vault key v1";
DATA_BLOB entropyBlob() {
    return DATA_BLOB{static_cast<DWORD>(sizeof kEntropy - 1), reinterpret_cast<BYTE*>(const_cast<char*>(kEntropy))};
}
}  // namespace

DpapiSealer::DpapiSealer(std::filesystem::path blobFile) : file_(std::move(blobFile)) {}

Status DpapiSealer::seal(const SecureBuffer& vaultKey) {
    if (vaultKey.size() != kVaultKeyBytes)
        return fail(ErrorCode::InvalidArgument, "bad vault key size");
    DATA_BLOB in{static_cast<DWORD>(vaultKey.size()), const_cast<BYTE*>(vaultKey.data())};
    DATA_BLOB entropy = entropyBlob();
    DATA_BLOB out{};
    if (!::CryptProtectData(&in, L"RemoteWM vault key", &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return fail(ErrorCode::Unavailable, "DPAPI CryptProtectData failed: " + std::to_string(::GetLastError()));
    std::vector<std::uint8_t> blob(out.pbData, out.pbData + out.cbData);
    ::LocalFree(out.pbData);
    return writeFileAtomic(file_, blob);
}

Result<SecureBuffer> DpapiSealer::unseal() {
    auto blob = readPrivateFile(file_, 64 * 1024);
    if (!blob)
        return std::unexpected(blob.error());
    DATA_BLOB in{static_cast<DWORD>(blob->size()), blob->data()};
    DATA_BLOB entropy = entropyBlob();
    DATA_BLOB out{};
    if (!::CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return fail(ErrorCode::Unauthenticated,
                    "DPAPI could not unseal the vault key (other user, password reset, or tampered blob): " +
                        std::to_string(::GetLastError()));
    Result<SecureBuffer> key =
        out.cbData == kVaultKeyBytes
            ? SecureBuffer::allocate(kVaultKeyBytes)
            : Result<SecureBuffer>(fail(ErrorCode::ProtocolError, "unsealed key has wrong size"));
    if (key)
        std::memcpy(key->data(), out.pbData, kVaultKeyBytes);
    ::SecureZeroMemory(out.pbData, out.cbData);
    ::LocalFree(out.pbData);
    return key;
}

Status DpapiSealer::erase() {
    std::error_code ec;
    std::filesystem::remove(file_, ec);
    if (ec)
        return fail(ErrorCode::IoError, "remove sealed key file");
    return {};
}

}  // namespace remotewm::vault
