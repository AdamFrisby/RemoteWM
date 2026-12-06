#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "remotewm/transfer/sender.h"

namespace remotewm::transfer {

// ---- FdFileSource ---------------------------------------------------------------------------------------------
Result<std::shared_ptr<FdFileSource>> FdFileSource::openAll(const LocalManifest& local) {
    if (local.localPaths.size() != local.manifest.entries.size())
        return fail(ErrorCode::InvalidArgument, "local paths do not match the manifest");
    const std::size_t files = local.manifest.fileCount();
    rlimit rl{};
    if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < files + 256 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = std::min<rlim_t>(rl.rlim_max, static_cast<rlim_t>(files + 256));
        ::setrlimit(RLIMIT_NOFILE, &rl);
    }
    auto src = std::make_shared<FdFileSource>();
    for (std::size_t i = 0; i < local.manifest.entries.size(); ++i) {
        const Entry& e = local.manifest.entries[i];
        if (e.kind != EntryKind::File)
            continue;
        UniqueFd fd(::open(local.localPaths[i].c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK));
        if (!fd) {
            if (errno == EMFILE || errno == ENFILE)
                return fail(ErrorCode::ResourceExhausted, "too many open files");
            return fail(ErrorCode::IoError, std::string("source_changed: ") + std::strerror(errno));
        }
        struct stat st{};
        if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || static_cast<std::uint64_t>(st.st_size) != e.size)
            return fail(ErrorCode::IoError, "source_changed");
        const int fl = ::fcntl(fd.get(), F_GETFL);
        if (fl >= 0)
            ::fcntl(fd.get(), F_SETFL, fl & ~O_NONBLOCK);
        src->adopt(e.id, std::move(fd));
    }
    return src;
}

void FdFileSource::adopt(std::uint32_t entry, UniqueFd fd) {
    fds_[entry] = std::move(fd);
}

Status FdFileSource::read(const Entry& entry, std::uint64_t offset, std::span<std::uint8_t> out) {
    auto it = fds_.find(entry.id);
    if (it == fds_.end())
        return fail(ErrorCode::NotFound, "no descriptor for this entry");
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n =
            ::pread(it->second.get(), out.data() + done, out.size() - done, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return fail(ErrorCode::IoError, reason::kIo);
        }
        if (n == 0)
            return fail(ErrorCode::IoError, reason::kSourceChanged);  // shorter than declared
        done += static_cast<std::size_t>(n);
    }
    return {};
}

}  // namespace remotewm::transfer
