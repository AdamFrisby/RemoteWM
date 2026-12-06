#include "remotewm/transfer/receiver.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

namespace remotewm::transfer {

// ---- RangeSet -------------------------------------------------------------------------------------------------
void RangeSet::add(std::uint64_t b, std::uint64_t e) {
    if (b >= e)
        return;
    auto it = ranges_.upper_bound(b);
    if (it != ranges_.begin()) {
        auto prev = std::prev(it);
        if (prev->second >= b) {
            it = prev;
        }
    }
    while (it != ranges_.end() && it->first <= e) {
        b = std::min(b, it->first);
        e = std::max(e, it->second);
        covered_ -= it->second - it->first;
        it = ranges_.erase(it);
    }
    ranges_[b] = e;
    covered_ += e - b;
}

void RangeSet::remove(std::uint64_t b, std::uint64_t e) {
    if (b >= e)
        return;
    auto it = ranges_.upper_bound(b);
    if (it != ranges_.begin())
        --it;
    while (it != ranges_.end() && it->first < e) {
        const std::uint64_t rb = it->first, re = it->second;
        if (re <= b) {
            ++it;
            continue;
        }
        covered_ -= re - rb;
        it = ranges_.erase(it);
        if (rb < b) {
            ranges_[rb] = b;
            covered_ += b - rb;
        }
        if (re > e) {
            ranges_[e] = re;
            covered_ += re - e;
            break;
        }
    }
}

bool RangeSet::contains(std::uint64_t b, std::uint64_t e) const {
    if (b >= e)
        return true;
    auto it = ranges_.upper_bound(b);
    if (it == ranges_.begin())
        return false;
    --it;
    return it->first <= b && it->second >= e;
}

std::uint64_t RangeSet::runFrom(std::uint64_t from) const {
    auto it = ranges_.upper_bound(from);
    if (it == ranges_.begin())
        return 0;
    --it;
    return it->second > from && it->first <= from ? it->second - from : 0;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> RangeSet::missing(std::uint64_t b, std::uint64_t e) const {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    std::uint64_t cur = b;
    auto it = ranges_.upper_bound(b);
    if (it != ranges_.begin())
        --it;
    for (; it != ranges_.end() && cur < e; ++it) {
        if (it->second <= cur)
            continue;
        if (it->first > cur)
            out.emplace_back(cur, std::min(it->first, e));
        cur = std::max(cur, it->second);
    }
    if (cur < e)
        out.emplace_back(cur, e);
    return out;
}

// ---- Receiver -------------------------------------------------------------------------------------------------
Receiver::Receiver(const Offer& offer, std::shared_ptr<StagingRoot> root, std::unique_ptr<StagedTransfer> staged,
                   std::vector<std::string> local, ReceiverOptions options)
    : id_(offer.id),
      manifest_(offer.manifest),
      root_(std::move(root)),
      staged_(std::move(staged)),
      local_(std::move(local)),
      options_(std::move(options)),
      speculative_(offer.speculative) {
    options_.readBytes = std::clamp<std::uint32_t>(options_.readBytes, 4096, options_.limits.maxReadBytes);
    options_.parallelFiles = std::max<std::uint32_t>(options_.parallelFiles, 1);
    options_.windowBytes = std::max<std::uint64_t>(options_.windowBytes, options_.readBytes);
}

Receiver::~Receiver() = default;

Result<std::shared_ptr<Receiver>> Receiver::create(const Offer& offer, std::shared_ptr<StagingRoot> root,
                                                   ReceiverOptions options) {
    if (!root)
        return fail(ErrorCode::InvalidArgument, "no staging root");
    if (auto s = validateManifest(offer.manifest, options.limits); !s)
        return std::unexpected(s.error());
    auto local = transfer::localPaths(offer.manifest, options.os, options.limits.maxNameUnits);
    if (!local)
        return std::unexpected(local.error());
    auto staged = root->create(offer.id);
    if (!staged)
        return std::unexpected(staged.error());
    std::shared_ptr<Receiver> r(new Receiver(offer, root, std::move(*staged), std::move(*local), std::move(options)));
    if (auto s = r->setup(); !s) {
        root->remove(offer.id);
        return std::unexpected(s.error());
    }
    return r;
}

Status Receiver::setup() {
    std::vector<std::uint32_t> small, large;
    for (std::size_t i = 0; i < manifest_.entries.size(); ++i) {
        const Entry& e = manifest_.entries[i];
        progress_.bytesTotal += e.kind == EntryKind::File ? e.size : 0;
        if (e.kind == EntryKind::Directory) {
            if (auto s = staged_->makeDirectory(local_[i]); !s)
                return s;
            continue;
        }
        ++progress_.filesTotal;
        File f;
        f.entry = e.id;
        f.index = i;
        f.size = e.size;
        if (e.size == 0) {  // nothing to fetch: staged right away (an empty file has the well-known digest)
            if (auto fd = staged_->openPartial(e.id, true); !fd)
                return std::unexpected(fd.error());
            if (auto s = staged_->finalize(e.id, local_[i], e.mtimeNs); !s)
                return s;
            f.complete = f.created = f.digestAsked = true;
            ++progress_.filesComplete;
        } else {
            (e.size <= options_.smallFileBytes ? small : large).push_back(e.id);
        }
        files_.emplace(e.id, std::move(f));
    }
    std::stable_sort(small.begin(), small.end(),
                     [&](std::uint32_t a, std::uint32_t b) { return files_[a].size < files_[b].size; });
    order_ = std::move(small);
    order_.insert(order_.end(), large.begin(), large.end());
    checkCompleteLocked();
    return {};
}

std::string Receiver::filesPath() const {
    return staged_->filesPath();
}

std::vector<std::string> Receiver::topLevelPaths() const {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < manifest_.entries.size(); ++i)
        if (manifest_.entries[i].path.find('/') == std::string::npos)
            out.push_back(staged_->absolute(local_[i]));
    return out;
}

std::optional<std::size_t> Receiver::indexOf(std::uint32_t entry) const {
    for (std::size_t i = 0; i < manifest_.entries.size(); ++i)
        if (manifest_.entries[i].id == entry)
            return i;
    return std::nullopt;
}

void Receiver::notify() {
    cv_.notify_all();
}

void Receiver::failLocked(std::string reason) {
    if (state_ != State::Receiving)
        return;
    state_ = State::Failed;
    error_ = std::move(reason);
    outstanding_.clear();
    demandQueue_.clear();
    cv_.notify_all();
}

Status Receiver::handle(const Message& message) {
    if (transferIdOf(message) != id_)
        return fail(ErrorCode::InvalidArgument, "message for another transfer");
    Status result;
    Progress snapshot;
    bool progressed = false, wakeUp = false;
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::Receiving)
            return {};
        const Progress before = progress_;
        if (auto* d = std::get_if<Data>(&message)) {
            result = onData(*d);
        } else if (auto* f = std::get_if<ReadFailed>(&message)) {
            auto it = outstanding_.find(f->req);
            if (it == outstanding_.end()) {
                result = fail(ErrorCode::ProtocolError, "read_failed for an unknown request");
            } else if (f->reason == reason::kBusy) {
                File& file = files_[it->second.entry];
                file.asked.remove(it->second.offset, it->second.offset + it->second.length);
                if (it->second.priority == Priority::Background)
                    backgroundInFlight_ -= it->second.length;
                else
                    --demandInFlight_;
                outstanding_.erase(it);
                wakeUp = true;  // asked again on the next poll
            } else {
                result = fail(ErrorCode::IoError, f->reason);
            }
        } else if (auto* g = std::get_if<DigestReply>(&message)) {
            result = onDigest(*g);
        } else if (auto* c = std::get_if<Cancel>(&message)) {
            cancelSent_ = true;  // the peer ended it: nothing to tell it
            failLocked(c->reason);
        } else if (std::holds_alternative<Offer>(message)) {
            // A re-offer after a reconnect: must be the same manifest.
            if (!(std::get<Offer>(message).manifest == manifest_))
                result = fail(ErrorCode::ProtocolError, "re-offer with another manifest");
            else
                accepted_ = false, wakeUp = true;
        } else {
            result = fail(ErrorCode::ProtocolError, std::string("unexpected ") + typeName(message) + " for a receiver");
        }
        if (!result) {
            const std::string why = result.error().code == ErrorCode::ProtocolError ? reason::kProtocol
                                    : result.error().message.empty()                ? reason::kIo
                                                                                    : result.error().message;
            failLocked(why.size() <= options_.limits.maxReasonBytes ? why : std::string(reason::kIo));
            wakeUp = true;  // the Cancel goes out on the next poll
        }
        checkCompleteLocked();
        snapshot = progress_;
        progressed = !(snapshot == before);
        if (progressed)
            wakeUp = true;
    }
    cv_.notify_all();
    if (progressed && options_.onProgress)
        options_.onProgress(snapshot);
    if (wakeUp && options_.wake)
        options_.wake();
    return result;
}

Status Receiver::onData(const Data& d) {
    auto it = outstanding_.find(d.req);
    if (it == outstanding_.end())
        return fail(ErrorCode::ProtocolError, "data for an unknown request");
    const Outstanding o = it->second;
    if (d.flags != 0)
        return fail(ErrorCode::ProtocolError, "compressed data is not negotiated");
    if (d.entry != o.entry || d.offset != o.offset)
        return fail(ErrorCode::ProtocolError, "data does not match its request");
    File& f = files_[o.entry];
    // More bytes than asked for, or past the declared size: a size lie.
    if (d.bytes.size() != o.length || d.offset + d.bytes.size() > f.size)
        return fail(ErrorCode::ProtocolError, reason::kSizeExceeded);
    outstanding_.erase(it);
    if (o.priority == Priority::Background)
        backgroundInFlight_ -= o.length;
    else
        --demandInFlight_;
    auto fd = staged_->openPartial(f.entry, !f.created);
    if (!fd)
        return fail(ErrorCode::IoError, reason::kIo);
    f.created = true;
    std::size_t done = 0;
    while (done < d.bytes.size()) {
        const ssize_t n =
            ::pwrite(fd->get(), d.bytes.data() + done, d.bytes.size() - done, static_cast<off_t>(d.offset + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return fail(ErrorCode::IoError, reason::kIo);
        done += static_cast<std::size_t>(n);
    }
    const std::uint64_t before = f.have.covered();
    f.have.add(d.offset, d.offset + d.bytes.size());
    f.asked.remove(d.offset, d.offset + d.bytes.size());
    progress_.bytesReceived += f.have.covered() - before;
    if (d.offset == f.hashed) {
        f.sha.update(d.bytes.data(), d.bytes.size());
        f.hashed += d.bytes.size();
    }
    return hashForwardLocked(f);
}

// Extends the running hash over data that is now contiguous (demand reads that arrived ahead of it).
Status Receiver::hashForwardLocked(File& f) {
    std::uint64_t run = f.have.runFrom(f.hashed);
    if (run == 0)
        return {};
    auto fd = staged_->openPartialReadOnly(f.entry);
    if (!fd)
        return fail(ErrorCode::IoError, reason::kIo);
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(std::min<std::uint64_t>(run, 1u << 20)));
    while (run > 0) {
        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(run, buf.size()));
        const ssize_t n = ::pread(fd->get(), buf.data(), want, static_cast<off_t>(f.hashed));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return fail(ErrorCode::IoError, reason::kIo);
        f.sha.update(buf.data(), static_cast<std::size_t>(n));
        f.hashed += static_cast<std::uint64_t>(n);
        run -= static_cast<std::uint64_t>(n);
    }
    return {};
}

Status Receiver::onDigest(const DigestReply& d) {
    auto it = files_.find(d.entry);
    if (it == files_.end() || !it->second.digestAsked || it->second.complete)
        return fail(ErrorCode::ProtocolError, "unexpected digest");
    File& f = it->second;
    if (f.hashed != f.size)
        return fail(ErrorCode::Internal, reason::kIo);
    if (f.sha.finish() != d.sha256)
        return fail(ErrorCode::IoError, reason::kHashMismatch);
    const Entry& e = manifest_.entries[f.index];
    if (auto s = staged_->finalize(f.entry, local_[f.index], e.mtimeNs); !s)
        return fail(ErrorCode::IoError, reason::kIo);
    f.complete = true;
    ++progress_.filesComplete;
    return {};
}

void Receiver::checkCompleteLocked() {
    if (state_ != State::Receiving || progress_.filesComplete != progress_.filesTotal)
        return;
    for (auto it = manifest_.entries.rbegin(); it != manifest_.entries.rend(); ++it)  // children before parents
        if (it->kind == EntryKind::Directory)
            staged_->setDirectoryTime(local_[static_cast<std::size_t>(&*it - manifest_.entries.data())], it->mtimeNs);
    staged_->markComplete();
    state_ = State::Complete;
    cv_.notify_all();
}

bool Receiver::requestLocked(File& f, std::uint64_t b, std::uint64_t e, Priority p, std::vector<Message>* out) {
    bool any = false;
    for (auto [mb, me] : f.have.missing(b, e)) {
        for (auto [ab, ae] : f.asked.missing(mb, me)) {
            for (std::uint64_t off = ab; off < ae;) {
                const auto len = static_cast<std::uint32_t>(std::min<std::uint64_t>(options_.readBytes, ae - off));
                ReadRequest r{id_, nextReq_++, f.entry, off, len, p};
                if (nextReq_ == 0)
                    nextReq_ = 1;
                outstanding_[r.req] = Outstanding{f.entry, off, len, p};
                f.asked.add(off, off + len);
                if (p == Priority::Background)
                    backgroundInFlight_ += len;
                else {
                    ++demandInFlight_;
                    ++progress_.demandReads;
                }
                if (out)
                    out->emplace_back(std::in_place_type<ReadRequest>, r);
                else
                    demandQueue_.push_back(r);
                off += len;
                any = true;
            }
        }
    }
    return any;
}

void Receiver::scheduleLocked(std::vector<Message>& out) {
    if (!accepted_) {
        out.push_back(Accept{id_});
        accepted_ = true;
    }
    for (auto& r : demandQueue_)
        out.push_back(r);
    demandQueue_.clear();
    // Background prefetch: small files first, then large ones in order; a bounded number of files at once.
    std::uint32_t active = 0;
    for (std::uint32_t id : order_) {
        File& f = files_[id];
        if (f.complete || f.have.covered() == f.size)
            continue;
        if (!f.asked.empty())
            ++active;
    }
    for (std::uint32_t id : order_) {
        if (backgroundInFlight_ >= options_.windowBytes)
            break;
        File& f = files_[id];
        if (f.complete || f.have.covered() == f.size)
            continue;
        if (speculative_ && (f.size > options_.smallFileBytes || speculativeAsked_ >= options_.speculativeBudget))
            break;
        const bool wasActive = !f.asked.empty();
        if (!wasActive && active >= options_.parallelFiles)
            break;
        bool asked = false;
        for (auto [mb, me] : f.have.missing(0, f.size)) {
            for (auto [ab, ae] : f.asked.missing(mb, me)) {
                for (std::uint64_t off = ab; off < ae && backgroundInFlight_ < options_.windowBytes;) {
                    const std::uint64_t end = std::min<std::uint64_t>(ae, off + options_.readBytes);
                    requestLocked(f, off, end, Priority::Background, &out);
                    if (speculative_)
                        speculativeAsked_ += end - off;
                    off = end;
                    asked = true;
                }
                if (backgroundInFlight_ >= options_.windowBytes)
                    break;
            }
            if (backgroundInFlight_ >= options_.windowBytes)
                break;
        }
        if (asked && !wasActive)
            ++active;
    }
    for (auto& [id, f] : files_)
        if (!f.complete && !f.digestAsked && f.have.covered() == f.size) {
            f.digestAsked = true;
            out.push_back(DigestRequest{id_, id});
        }
}

std::vector<Message> Receiver::poll() {
    std::vector<Message> out;
    std::lock_guard lock(mutex_);
    if (state_ == State::Failed) {
        if (!cancelSent_) {
            cancelSent_ = true;
            out.push_back(Cancel{id_, error_});
        }
        return out;
    }
    if (!connected_)
        return out;
    if (state_ == State::Complete) {
        if (!accepted_) {
            out.push_back(Accept{id_});
            accepted_ = true;
        }
        if (!completeSent_) {
            completeSent_ = true;
            out.push_back(Complete{id_});
        }
        return out;
    }
    scheduleLocked(out);
    return out;
}

Result<std::size_t> Receiver::read(std::uint32_t entry, std::uint64_t offset, std::span<std::uint8_t> out,
                                   std::chrono::milliseconds timeout) {
    UniqueFd fd;
    std::size_t len = 0;
    {
        std::unique_lock lock(mutex_);
        auto it = files_.find(entry);
        if (it == files_.end())
            return fail(ErrorCode::NotFound, "no such file entry");
        File& f = it->second;
        if (offset >= f.size || out.empty())
            return std::size_t{0};
        len = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), f.size - offset));
        const std::uint64_t end = offset + len;
        bool asked = false;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            if (state_ == State::Failed)
                return fail(ErrorCode::IoError, error_.empty() ? reason::kIo : error_);
            if (f.complete || f.have.contains(offset, end))
                break;
            if (!connected_)
                return fail(ErrorCode::IoError, reason::kDisconnected);
            if (!asked) {
                ++f.demandWaiters;
                const bool any = requestLocked(f, offset, end, Priority::Demand, nullptr);
                asked = true;
                if (any && options_.wake) {
                    lock.unlock();
                    options_.wake();
                    lock.lock();
                    continue;
                }
            }
            if (cv_.wait_until(lock, deadline) == std::cv_status::timeout &&
                !(f.complete || f.have.contains(offset, end))) {
                --f.demandWaiters;
                return fail(ErrorCode::Timeout, "range did not arrive in time");
            }
        }
        if (asked)
            --f.demandWaiters;
        auto opened = f.complete ? staged_->openFinal(local_[f.index]) : staged_->openPartialReadOnly(f.entry);
        if (!opened)
            return fail(ErrorCode::IoError, reason::kIo);
        fd = std::move(*opened);
    }
    std::size_t done = 0;
    while (done < len) {
        const ssize_t n = ::pread(fd.get(), out.data() + done, len - done, static_cast<off_t>(offset + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return fail(ErrorCode::IoError, reason::kIo);
        done += static_cast<std::size_t>(n);
    }
    return done;
}

void Receiver::commit() {
    {
        std::lock_guard lock(mutex_);
        speculative_ = false;
    }
    if (options_.wake)
        options_.wake();
}

bool Receiver::speculative() const {
    std::lock_guard lock(mutex_);
    return speculative_;
}

void Receiver::setConnected(bool connected) {
    {
        std::lock_guard lock(mutex_);
        if (connected_ == connected)
            return;
        connected_ = connected;
        if (!connected) {
            for (auto& [req, o] : outstanding_)
                files_[o.entry].asked.remove(o.offset, o.offset + o.length);
            outstanding_.clear();
            demandQueue_.clear();
            backgroundInFlight_ = 0;
            demandInFlight_ = 0;
        } else {
            accepted_ = false;  // the new connection gets an Accept first
            completeSent_ = false;
            for (auto& [id, f] : files_)
                if (!f.complete)
                    f.digestAsked = false;
        }
    }
    cv_.notify_all();
    if (connected && options_.wake)
        options_.wake();
}

Cancel Receiver::cancel(std::string why) {
    {
        std::lock_guard lock(mutex_);
        cancelSent_ = true;
        if (state_ == State::Receiving)
            failLocked(why);
    }
    cv_.notify_all();
    discard();
    return Cancel{id_, std::move(why)};
}

Cancel Receiver::cancelMessage() const {
    std::lock_guard lock(mutex_);
    return Cancel{id_, error_.empty() ? std::string(reason::kUser) : error_};
}

void Receiver::discard() {
    root_->remove(id_);
}

Receiver::State Receiver::state() const {
    std::lock_guard lock(mutex_);
    return state_;
}
const std::string Receiver::error() const {
    std::lock_guard lock(mutex_);
    return error_;
}
Progress Receiver::progress() const {
    std::lock_guard lock(mutex_);
    return progress_;
}
Receiver::FileStatus Receiver::fileStatus(std::uint32_t entry) const {
    std::lock_guard lock(mutex_);
    auto it = files_.find(entry);
    if (it == files_.end())
        return FileStatus::Missing;
    if (it->second.complete)
        return FileStatus::Complete;
    return it->second.have.empty() ? FileStatus::Missing : FileStatus::Partial;
}
bool Receiver::waitComplete(std::chrono::milliseconds timeout) const {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, timeout, [&] { return state_ != State::Receiving; }) && state_ == State::Complete;
}

}  // namespace remotewm::transfer
