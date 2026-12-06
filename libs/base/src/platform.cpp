#define __STDC_WANT_LIB_EXT1__ 1  // memset_s (macOS)
#include "remotewm/base/platform.h"

#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace remotewm::platform {

void secureZero(void* p, std::size_t n) noexcept {
    if (!p || !n)
        return;
#ifdef __APPLE__
    (void)::memset_s(p, n, 0, n);
#else
    ::explicit_bzero(p, n);
#endif
}
std::uint32_t processId() noexcept {
    return static_cast<std::uint32_t>(::getpid());
}
std::uint64_t residentSetBytes() noexcept {
    std::uint64_t size = 0, rss = 0;
    if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
        const int n = std::fscanf(f, "%llu %llu", reinterpret_cast<unsigned long long*>(&size),
                                  reinterpret_cast<unsigned long long*>(&rss));
        std::fclose(f);
        if (n == 2)
            return rss * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
    }
    return 0;
}
void closeDescriptor(int fd) noexcept {
    if (fd >= 0)
        ::close(fd);
}
long readAt(int fd, void* buf, std::size_t len, std::uint64_t offset) noexcept {
    for (;;) {
        const ssize_t n = ::pread(fd, buf, len, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR)
            continue;
        return static_cast<long>(n);
    }
}
long writeAt(int fd, const void* buf, std::size_t len, std::uint64_t offset) noexcept {
    for (;;) {
        const ssize_t n = ::pwrite(fd, buf, len, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR)
            continue;
        return static_cast<long>(n);
    }
}
std::string pathUtf8(const std::filesystem::path& p) {
    return p.string();
}
std::filesystem::path pathFromUtf8(const std::string& utf8) {
    return std::filesystem::path(utf8);
}
Status lowerProcessIntegrity() {
    return fail(ErrorCode::Unsupported, "integrity levels are a Windows concept");
}
std::string currentUserId() {
    return std::to_string(::getuid());
}
bool restrictToCurrentUser(const std::filesystem::path& path) noexcept {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0)
        return false;
    return ::chmod(path.c_str(), S_ISDIR(st.st_mode) ? 0700 : 0600) == 0;
}

}  // namespace remotewm::platform
