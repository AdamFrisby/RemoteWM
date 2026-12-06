#include <fcntl.h>
#include <sodium.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "remotewm/stream/session.h"

namespace remotewm::stream {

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

}  // namespace remotewm::stream
