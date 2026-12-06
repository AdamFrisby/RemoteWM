#include "dev_sealer.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

namespace remotewm::core {

Status InsecureDevFileSealer::seal(const vault::SecureBuffer& vaultKey) {
    const int fd = ::open(file_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return fail(ErrorCode::IoError, "cannot write dev vault key file");
    const auto n = ::write(fd, vaultKey.data(), vaultKey.size());
    ::close(fd);
    if (n != static_cast<ssize_t>(vaultKey.size()))
        return fail(ErrorCode::IoError, "short write of dev vault key");
    return {};
}

Result<vault::SecureBuffer> InsecureDevFileSealer::unseal() {
    const int fd = ::open(file_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return fail(ErrorCode::NotFound, "no dev vault key file");
    std::vector<std::uint8_t> buf(4096);
    const auto n = ::read(fd, buf.data(), buf.size());
    ::close(fd);
    if (n <= 0)
        return fail(ErrorCode::IoError, "cannot read dev vault key file");
    auto out = vault::SecureBuffer::copyFrom({buf.data(), static_cast<std::size_t>(n)});
    vault::secureZero(buf.data(), buf.size());
    return out;
}

Status InsecureDevFileSealer::erase() {
    ::unlink(file_.c_str());
    return {};
}

}  // namespace remotewm::core
