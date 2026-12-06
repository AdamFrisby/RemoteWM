// FdFileSource on Windows (ADR 0016): file HANDLEs carried as ints, positional reads with OVERLAPPED offsets.
#include "remotewm/base/platform.h"
#include "remotewm/transfer/sender.h"

namespace remotewm::transfer {

Result<std::shared_ptr<FdFileSource>> FdFileSource::openAll(const LocalManifest& local) {
    if (local.localPaths.size() != local.manifest.entries.size())
        return fail(ErrorCode::InvalidArgument, "local paths do not match the manifest");
    auto src = std::make_shared<FdFileSource>();
    for (std::size_t i = 0; i < local.manifest.entries.size(); ++i) {
        const Entry& e = local.manifest.entries[i];
        if (e.kind != EntryKind::File)
            continue;
        auto fd = openSourceFile(local.localPaths[i], e.size);
        if (!fd) {
            if (fd.error().code == ErrorCode::ResourceExhausted)
                return fail(ErrorCode::ResourceExhausted, "too many open files");
            return fail(ErrorCode::IoError, "source_changed");
        }
        src->adopt(e.id, std::move(*fd));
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
        const long n = platform::readAt(it->second.get(), out.data() + done, out.size() - done, offset + done);
        if (n < 0)
            return fail(ErrorCode::IoError, reason::kIo);
        if (n == 0)
            return fail(ErrorCode::IoError, reason::kSourceChanged);  // shorter than declared
        done += static_cast<std::size_t>(n);
    }
    return {};
}

}  // namespace remotewm::transfer
