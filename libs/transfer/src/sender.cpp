#include "rws/transfer/sender.h"

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace rws::transfer {

// ---- FdFileSource ---------------------------------------------------------------------------------------------
Result<std::shared_ptr<FdFileSource>> FdFileSource::openAll(const LocalManifest& local) {
    if (local.localPaths.size() != local.manifest.entries.size()) return fail(ErrorCode::InvalidArgument, "local paths do not match the manifest");
    const std::size_t files = local.manifest.fileCount();
    rlimit rl{};
    if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < files + 256 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = std::min<rlim_t>(rl.rlim_max, static_cast<rlim_t>(files + 256));
        ::setrlimit(RLIMIT_NOFILE, &rl);
    }
    auto src = std::make_shared<FdFileSource>();
    for (std::size_t i = 0; i < local.manifest.entries.size(); ++i) {
        const Entry& e = local.manifest.entries[i];
        if (e.kind != EntryKind::File) continue;
        UniqueFd fd(::open(local.localPaths[i].c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK));
        if (!fd) {
            if (errno == EMFILE || errno == ENFILE) return fail(ErrorCode::ResourceExhausted, "too many open files");
            return fail(ErrorCode::IoError, std::string("source_changed: ") + std::strerror(errno));
        }
        struct stat st{};
        if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || static_cast<std::uint64_t>(st.st_size) != e.size)
            return fail(ErrorCode::IoError, "source_changed");
        const int fl = ::fcntl(fd.get(), F_GETFL);
        if (fl >= 0) ::fcntl(fd.get(), F_SETFL, fl & ~O_NONBLOCK);
        src->adopt(e.id, std::move(fd));
    }
    return src;
}

void FdFileSource::adopt(std::uint32_t entry, UniqueFd fd) { fds_[entry] = std::move(fd); }

Status FdFileSource::read(const Entry& entry, std::uint64_t offset, std::span<std::uint8_t> out) {
    auto it = fds_.find(entry.id);
    if (it == fds_.end()) return fail(ErrorCode::NotFound, "no descriptor for this entry");
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::pread(it->second.get(), out.data() + done, out.size() - done, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return fail(ErrorCode::IoError, reason::kIo);
        }
        if (n == 0) return fail(ErrorCode::IoError, reason::kSourceChanged);  // shorter than declared
        done += static_cast<std::size_t>(n);
    }
    return {};
}

// ---- Sender ---------------------------------------------------------------------------------------------------
Sender::Sender(TransferId id, Manifest manifest, std::shared_ptr<FileSource> source, SenderOptions options)
    : id_(id), manifest_(std::move(manifest)), source_(std::move(source)), options_(options) {
    for (std::size_t i = 0; i < manifest_.entries.size(); ++i) index_[manifest_.entries[i].id] = i;
}

Sender::~Sender() {
    if (source_) source_->close();
}

Offer Sender::offer(bool speculative) const { return Offer{id_, manifest_, speculative}; }

const Entry* Sender::entry(std::uint32_t id) const {
    auto it = index_.find(id);
    return it == index_.end() ? nullptr : &manifest_.entries[it->second];
}

void Sender::finish(State s, std::string error) {
    if (finished()) return;
    state_ = s;
    error_ = std::move(error);
    demand_.clear();
    background_.clear();
    if (source_) source_->close();  // descriptors are released as soon as the transfer ends
}

Status Sender::handle(const Message& message) {
    if (transferIdOf(message) != id_) return fail(ErrorCode::InvalidArgument, "message for another transfer");
    if (finished()) return {};
    if (auto* r = std::get_if<ReadRequest>(&message)) {
        if (state_ == State::Offered) state_ = State::Accepted;  // a read implies acceptance
        if (demand_.size() + background_.size() >= options_.maxQueuedReads) {
            background_.push_front(Job{*r, false, 0});  // answered ReadFailed busy below (front: answered first)
            background_.front().entry = UINT32_MAX;
            return {};
        }
        (r->priority == Priority::Demand ? demand_ : background_).push_back(Job{*r, false, 0});
        return {};
    }
    if (auto* d = std::get_if<DigestRequest>(&message)) {
        const Entry* e = entry(d->entry);
        if (!e || e->kind != EntryKind::File) {
            if (++violations_ > options_.maxViolations) { finish(State::Failed, reason::kProtocol); return fail(ErrorCode::ProtocolError, "bad digest requests"); }
            return {};
        }
        background_.push_back(Job{{}, true, d->entry});
        return {};
    }
    if (std::holds_alternative<Accept>(message)) {
        if (state_ == State::Offered) state_ = State::Accepted;
        return {};
    }
    if (std::holds_alternative<Complete>(message)) { finish(State::Complete); return {}; }
    if (auto* c = std::get_if<Cancel>(&message)) { finish(State::Cancelled, c->reason); return {}; }
    if (std::holds_alternative<Pull>(message)) { reoffer_ = true; return {}; }
    // Offer / Data / ReadFailed / DigestReply are receiver-bound: a peer sending them to a sender is broken.
    finish(State::Failed, reason::kProtocol);
    return fail(ErrorCode::ProtocolError, std::string("unexpected ") + typeName(message) + " for a sender");
}

bool Sender::pending() const noexcept { return !finished() && (reoffer_ || !demand_.empty() || !background_.empty()); }

std::optional<Message> Sender::next() {
    if (finished()) return std::nullopt;
    if (reoffer_) { reoffer_ = false; return offer(); }
    std::deque<Job>& q = !demand_.empty() ? demand_ : background_;
    if (q.empty()) return std::nullopt;
    const Job job = q.front();
    q.pop_front();
    if (job.digest) return digest(job.entry);
    if (job.entry == UINT32_MAX) return ReadFailed{id_, job.read.req, reason::kBusy};
    return serve(job);
}

std::optional<Message> Sender::serve(const Job& job) {
    const ReadRequest& r = job.read;
    const Entry* e = entry(r.entry);
    // Only ranges inside the DECLARED size of a listed file: the descriptor may have grown since.
    if (!e || e->kind != EntryKind::File || r.length == 0 || r.length > options_.limits.maxReadBytes || r.offset > e->size ||
        e->size - r.offset < r.length) {
        if (++violations_ > options_.maxViolations) {
            finish(State::Failed, reason::kProtocol);
            return cancelMessage();
        }
        return ReadFailed{id_, r.req, reason::kBadRange};
    }
    Data d;
    d.id = id_;
    d.req = r.req;
    d.entry = r.entry;
    d.offset = r.offset;
    d.bytes.resize(r.length);
    if (auto s = source_->read(*e, r.offset, d.bytes); !s) {
        const std::string why = s.error().message.starts_with(reason::kSourceChanged) ? reason::kSourceChanged : reason::kIo;
        return ReadFailed{id_, r.req, why};
    }
    ++stats_.reads;
    if (r.priority == Priority::Demand) ++stats_.demandReads;
    stats_.bytesServed += r.length;
    Hash& h = hashes_[r.entry];
    if (r.offset <= h.upTo && r.offset + r.length > h.upTo) {  // extends the hashed prefix
        const std::uint64_t skip = h.upTo - r.offset;
        h.sha.update(d.bytes.data() + skip, d.bytes.size() - skip);
        h.upTo = r.offset + r.length;
    }
    return d;
}

std::optional<Message> Sender::digest(std::uint32_t id) {
    const Entry* e = entry(id);
    Hash& h = hashes_[id];
    std::vector<std::uint8_t> buf(std::min<std::uint64_t>(1u << 20, std::max<std::uint64_t>(e->size, 1)));
    while (h.upTo < e->size) {  // gaps the receiver never asked for in order (demand reads ahead, resumed data)
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), e->size - h.upTo));
        if (auto s = source_->read(*e, h.upTo, std::span(buf.data(), n)); !s) {
            finish(State::Failed, reason::kSourceChanged);
            return cancelMessage();
        }
        h.sha.update(buf.data(), n);
        h.upTo += n;
    }
    DigestReply reply{id_, id, h.sha.finish()};
    h.sha.reset();
    h.upTo = 0;
    ++stats_.digests;
    return reply;
}

void Sender::reset() {
    demand_.clear();
    background_.clear();
    reoffer_ = false;
}

Cancel Sender::cancel(std::string why) {
    finish(State::Cancelled, why);
    return Cancel{id_, std::move(why)};
}

Cancel Sender::cancelMessage() const { return Cancel{id_, error_.empty() ? std::string(reason::kProtocol) : error_}; }

}  // namespace rws::transfer
