#include <sodium.h>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstring>
#include <fstream>

#include "remotewm/base/platform.h"
#include "remotewm/stream/session.h"

namespace remotewm::stream {

#ifdef _WIN32
// Windows (ADR 0016; dev / test option `stream.psk_file`): the file is written with a DACL for the current user only.
namespace {
bool parseKey(const std::uint8_t* buf, std::size_t len, std::vector<std::uint8_t>& key);
}
Result<std::vector<std::uint8_t>> readKeyFile(const std::string& path) {
    std::ifstream f(platform::pathFromUtf8(path), std::ios::binary);
    if (!f)
        return fail(ErrorCode::NotFound, "key file " + path + " cannot be opened");
    std::uint8_t buf[130] = {};
    f.read(reinterpret_cast<char*>(buf), sizeof buf);
    std::size_t len = static_cast<std::size_t>(f.gcount());
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        --len;
    std::vector<std::uint8_t> key(32);
    const bool ok = parseKey(buf, len, key);
    sodium_memzero(buf, sizeof buf);
    if (!ok)
        return fail(ErrorCode::InvalidArgument, "key file must hold 32 raw bytes or 64 hex digits");
    return key;
}
remotewm::Status writeNewKeyFile(const std::string& path) {
    if (sodium_init() < 0)
        return fail(ErrorCode::Internal, "libsodium init failed");
    const auto native = platform::pathFromUtf8(path);
    std::uint8_t key[32];
    char hex[65];
    randombytes_buf(key, sizeof key);
    sodium_bin2hex(hex, sizeof hex, key, sizeof key);
    hex[64] = '\n';
    bool ok = false;
    {
        std::ofstream f(native, std::ios::binary | std::ios::trunc);
        ok = f && platform::restrictToCurrentUser(native) && f.write(hex, 65);
    }
    sodium_memzero(key, sizeof key);
    sodium_memzero(hex, sizeof hex);
    if (!ok)
        return fail(ErrorCode::IoError, "write key file");
    return {};
}
namespace {
bool parseKey(const std::uint8_t* buf, std::size_t len, std::vector<std::uint8_t>& key) {
    if (len == 32) {
        std::memcpy(key.data(), buf, 32);
        return true;
    }
    std::size_t out = 0;
    return len == 64 &&
           sodium_hex2bin(key.data(), 32, reinterpret_cast<const char*>(buf), 64, nullptr, &out, nullptr) == 0 &&
           out == 32;
}
}  // namespace
#else

Result<std::vector<std::uint8_t>> readKeyFile(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return fail(ErrorCode::NotFound, "key file " + path + ": " + std::strerror(errno));
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return fail(ErrorCode::InvalidArgument, "key file is not a regular file");
    }
    if (st.st_uid != ::getuid() || (st.st_mode & 077) != 0) {
        ::close(fd);
        return fail(ErrorCode::PermissionDenied, "key file must be owned by the caller and mode 0600");
    }
    std::uint8_t buf[130] = {};
    const ssize_t n = ::read(fd, buf, sizeof buf);
    ::close(fd);
    std::vector<std::uint8_t> key(32);
    std::size_t len = n > 0 ? static_cast<std::size_t>(n) : 0;
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        --len;
    bool ok = false;
    if (len == 32) {
        std::memcpy(key.data(), buf, 32);
        ok = true;
    } else if (len == 64) {
        std::size_t out = 0;
        ok = sodium_hex2bin(key.data(), 32, reinterpret_cast<const char*>(buf), 64, nullptr, &out, nullptr) == 0 &&
             out == 32;
    }
    sodium_memzero(buf, sizeof buf);
    if (!ok)
        return fail(ErrorCode::InvalidArgument, "key file must hold 32 raw bytes or 64 hex digits");
    return key;
}

remotewm::Status writeNewKeyFile(const std::string& path) {
    if (sodium_init() < 0)
        return fail(ErrorCode::Internal, "libsodium init failed");
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return fail(ErrorCode::IoError, "create " + path + ": " + std::strerror(errno));
    std::uint8_t key[32];
    char hex[65];
    randombytes_buf(key, sizeof key);
    sodium_bin2hex(hex, sizeof hex, key, sizeof key);
    hex[64] = '\n';
    const bool ok = ::write(fd, hex, 65) == 65;
    sodium_memzero(key, sizeof key);
    sodium_memzero(hex, sizeof hex);
    ::close(fd);
    if (!ok)
        return fail(ErrorCode::IoError, "write key file");
    return {};
}

#endif

}  // namespace remotewm::stream
