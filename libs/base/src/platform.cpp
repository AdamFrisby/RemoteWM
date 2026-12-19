#define __STDC_WANT_LIB_EXT1__ 1  // memset_s (macOS)
#include "remotewm/base/platform.h"

#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <seccomp.h>
#include <sys/prctl.h>
#endif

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
Status restrictProtocolWorker() {
#ifdef __linux__
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
        return fail(ErrorCode::PermissionDenied, "cannot set no_new_privs: " + std::string(std::strerror(errno)));

    scmp_filter_ctx filter = ::seccomp_init(SCMP_ACT_ALLOW);
    if (!filter)
        return fail(ErrorCode::ResourceExhausted, "cannot allocate worker syscall filter");
    // Thread creation, networking, descriptor passing, and audio/config file access remain available.
    int rc = ::seccomp_attr_set(filter, SCMP_FLTATR_CTL_TSYNC, 1);
    for (const char* name : {"execve", "execveat", "ptrace", "process_vm_readv", "process_vm_writev", "pidfd_getfd",
                             "bpf", "perf_event_open", "userfaultfd", "io_uring_setup", "unshare", "setns", "mount",
                             "umount2", "pivot_root"}) {
        if (rc != 0)
            break;
#ifdef REMOTEWM_LSAN_TEST_WORKER
        // The test-only LSan runtime traces its own threads during the exit leak check.
        if (std::strcmp(name, "ptrace") == 0)
            continue;
#endif
        const int syscall = ::seccomp_syscall_resolve_name(name);
        if (syscall >= 0)
            rc = ::seccomp_rule_add(filter, SCMP_ACT_ERRNO(EPERM), syscall, 0);
    }
    if (rc == 0)
        rc = ::seccomp_load(filter);
    ::seccomp_release(filter);
    if (rc != 0)
        return fail(ErrorCode::PermissionDenied, "cannot install worker syscall filter: " + std::string(std::strerror(-rc)));
#endif
    return {};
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
