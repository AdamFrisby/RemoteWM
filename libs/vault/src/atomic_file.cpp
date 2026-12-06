#include "remotewm/vault/atomic_file.h"

#include <fcntl.h>
#include <sodium.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

#include "remotewm/vault/secure_buffer.h"

namespace remotewm::vault {
namespace {
std::mutex g_faultMutex;
std::optional<std::size_t> g_failAfter;
bool g_leavePartial = false;

std::string errnoText(const char* what) {
    return std::string(what) + ": " + std::strerror(errno);
}
}  // namespace

namespace testhooks {
void failNextWriteAfter(std::optional<std::size_t> bytes) {
    std::lock_guard lock(g_faultMutex);
    g_failAfter = bytes;
}
void leavePartialTempOnFault(bool leave) {
    std::lock_guard lock(g_faultMutex);
    g_leavePartial = leave;
}
}  // namespace testhooks

Status writeFileAtomic(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
    if (!ensureCryptoInit())
        return fail(ErrorCode::Internal, "libsodium init failed");
    std::optional<std::size_t> failAfter;
    bool leavePartial = false;
    {
        std::lock_guard lock(g_faultMutex);
        failAfter = std::exchange(g_failAfter, std::nullopt);
        leavePartial = g_leavePartial;
    }

    char suffix[17];
    std::uint8_t rnd[8];
    randombytes_buf(rnd, sizeof rnd);
    sodium_bin2hex(suffix, sizeof suffix, rnd, sizeof rnd);
    std::filesystem::path tmp = path;
    tmp += std::string(".tmp.") + suffix;

    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return fail(ErrorCode::IoError, errnoText("create temp file"));
    auto abortWrite = [&](Error e, bool keepTemp = false) -> Status {
        ::close(fd);
        if (!keepTemp)
            ::unlink(tmp.c_str());
        return std::unexpected(std::move(e));
    };
    if (::fchmod(fd, 0600) != 0)
        return abortWrite({ErrorCode::IoError, errnoText("fchmod")});

    std::size_t off = 0;
    while (off < bytes.size()) {
        std::size_t want = bytes.size() - off;
        if (failAfter) {
            if (off >= *failAfter) {
                return abortWrite({ErrorCode::IoError, "injected write fault"}, leavePartial);
            }
            want = std::min(want, *failAfter - off);
        }
        ssize_t n = ::write(fd, bytes.data() + off, want);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return abortWrite({ErrorCode::IoError, errnoText("write")});
        }
        off += static_cast<std::size_t>(n);
    }
    if (failAfter && off >= *failAfter && *failAfter < bytes.size() + 1 && off < bytes.size()) {
        return abortWrite({ErrorCode::IoError, "injected write fault"}, leavePartial);
    }
    if (::fsync(fd) != 0)
        return abortWrite({ErrorCode::IoError, errnoText("fsync")});
    if (::close(fd) != 0) {
        ::unlink(tmp.c_str());
        return fail(ErrorCode::IoError, errnoText("close"));
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        Error e{ErrorCode::IoError, errnoText("rename")};
        ::unlink(tmp.c_str());
        return std::unexpected(std::move(e));
    }
    std::filesystem::path dir = path.parent_path();
    if (dir.empty())
        dir = ".";
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
    return {};
}

Result<std::vector<std::uint8_t>> readPrivateFile(const std::filesystem::path& path, std::size_t maxSize) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT)
            return fail(ErrorCode::NotFound, "file does not exist");
        return fail(ErrorCode::IoError, errnoText("open"));
    }
    struct stat st{};
    auto bail = [&](ErrorCode c, std::string m) -> Result<std::vector<std::uint8_t>> {
        ::close(fd);
        return fail(c, std::move(m));
    };
    if (::fstat(fd, &st) != 0)
        return bail(ErrorCode::IoError, errnoText("fstat"));
    if (!S_ISREG(st.st_mode))
        return bail(ErrorCode::PermissionDenied, "not a regular file");
    if (st.st_uid != ::geteuid())
        return bail(ErrorCode::PermissionDenied, "file not owned by current user");
    if ((st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        return bail(ErrorCode::PermissionDenied, "file is accessible to group/other; expected 0600");
    }
    if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > maxSize) {
        return bail(ErrorCode::ResourceExhausted, "file exceeds size limit");
    }
    std::vector<std::uint8_t> out(static_cast<std::size_t>(st.st_size));
    std::size_t off = 0;
    while (off < out.size()) {
        ssize_t n = ::read(fd, out.data() + off, out.size() - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return bail(ErrorCode::IoError, errnoText("read"));
        }
        if (n == 0)
            break;
        off += static_cast<std::size_t>(n);
    }
    ::close(fd);
    out.resize(off);
    return out;
}

}  // namespace remotewm::vault
