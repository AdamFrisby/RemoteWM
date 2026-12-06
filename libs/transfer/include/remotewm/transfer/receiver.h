// Receiving side of a transfer (ADR 0012, "latency first" amendment): stages the offered files and hydrates
// them in the background until everything is local and verified, while serving ON-DEMAND range reads (a lazy
// file system, a drop target reading the first bytes) ahead of the background prefetch.
//
// Scheduling (poll()):
//   1. demand reads (Priority::Demand) for ranges a reader is blocked on - always first, not limited by the
//      background window (they are capped separately);
//   2. background reads, while at most `windowBytes` are outstanding: small files (<= smallFileBytes) first in
//      ascending size order, then large files in manifest order; up to `parallelFiles` files in progress at
//      once, several reads per file in flight;
//   3. DigestRequest for every file whose bytes are all present; the receiver hashes what it wrote (as data
//      arrives, contiguously) and compares; a match finalises the file (fsync, mode 0644, mtime, rename into
//      files/); a mismatch fails the transfer ("hash_mismatch").
//   Speculative offers (hover before a drop) only prefetch up to `speculativeBudget` bytes, small files first,
//   until commit(). Background hydration otherwise always runs to completion.
//
// Hostile peers: Data must answer an outstanding request exactly (same entry, offset and length); anything else
// - unknown req, wrong offset, more bytes than requested or than the file's declared size ("size lie"), a
// compressed flag - is a protocol error that fails the whole transfer. Nothing is ever written outside the
// transfer's staging directory (staging.h).
//
// Thread safety: every public method may be called from any thread. read() blocks; the transport thread calls
// handle() / poll(). `wake` is invoked (without the lock held) when poll() has new work.
#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/transfer/manifest.h"
#include "remotewm/transfer/messages.h"
#include "remotewm/transfer/sanitize.h"
#include "remotewm/transfer/staging.h"

namespace remotewm::transfer {

// Disjoint half-open byte ranges [begin, end), merged on insert.
class RangeSet {
public:
    void add(std::uint64_t begin, std::uint64_t end);
    void remove(std::uint64_t begin, std::uint64_t end);
    bool contains(std::uint64_t begin, std::uint64_t end) const;  // whole range present (empty range: true)
    std::uint64_t covered() const noexcept { return covered_; }
    // Length of the run that starts at `from` and is fully present (0 when `from` is missing).
    std::uint64_t runFrom(std::uint64_t from) const;
    // Missing sub-ranges of [begin, end), in order.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> missing(std::uint64_t begin, std::uint64_t end) const;
    bool empty() const noexcept { return ranges_.empty(); }
    void clear() {
        ranges_.clear();
        covered_ = 0;
    }

private:
    std::map<std::uint64_t, std::uint64_t> ranges_;  // begin -> end
    std::uint64_t covered_ = 0;
};

struct Progress {
    std::uint64_t bytesTotal = 0, bytesReceived = 0;
    std::uint32_t filesTotal = 0, filesComplete = 0;
    std::uint64_t demandReads = 0;  // reads requested for blocked readers
    bool operator==(const Progress&) const = default;
};

struct ReceiverOptions {
    Limits limits{};
    TargetOs os = hostOs();
    std::uint32_t readBytes = 128u << 10;  // size of one background read (<= limits.maxReadBytes)
    std::uint64_t windowBytes = 2u << 20;  // outstanding background bytes
    std::uint32_t maxDemandReads = 64;     // outstanding demand reads
    std::uint32_t parallelFiles = 4;
    std::uint64_t smallFileBytes = 1u << 20;
    std::uint64_t speculativeBudget = 8u << 20;
    std::function<void()> wake;                       // poll() has something new (any thread, no lock held)
    std::function<void(const Progress&)> onProgress;  // after handle() changed progress (transport thread)
};

class Receiver {
public:
    enum class State { Receiving, Complete, Failed };
    enum class FileStatus { Missing, Partial, Complete };

    // Validates the offer's manifest against options.limits, plans sanitised local names, creates the transfer's
    // staging directory with its directory tree and finalises empty files. AlreadyExists when the staging
    // directory exists (a resumed transfer re-uses its live Receiver: see setConnected()).
    static Result<std::shared_ptr<Receiver>> create(const Offer& offer, std::shared_ptr<StagingRoot> root,
                                                    ReceiverOptions options = {});
    ~Receiver();

    const TransferId& id() const noexcept { return id_; }
    const Manifest& manifest() const noexcept { return manifest_; }
    // Sanitised local relative path per entry (index-aligned with manifest().entries).
    const std::vector<std::string>& localPaths() const noexcept { return local_; }
    std::string filesPath() const;
    // Absolute paths of the top-level entries inside files/: what a drop hands to the target application.
    std::vector<std::string> topLevelPaths() const;
    std::optional<std::size_t> indexOf(std::uint32_t entry) const;

    // Transport side.
    Status handle(const Message& message);  // ProtocolError / IoError: the transfer is Failed, send cancelMessage()
    std::vector<Message> poll();

    // Reader side: blocks until the requested range (clipped to the file's size) is present, then reads it.
    // Returns the number of bytes read (0 at/after end of file). IoError when the transfer failed or was
    // cancelled, or while disconnected and the range is missing; Timeout after `timeout`. Never returns bytes
    // that were not received for exactly that range.
    Result<std::size_t> read(std::uint32_t entry, std::uint64_t offset, std::span<std::uint8_t> out,
                             std::chrono::milliseconds timeout = std::chrono::seconds(120));

    void commit();  // a speculative transfer becomes a real one (prefetch everything)
    bool speculative() const;
    // Transport state. false: outstanding requests are forgotten, blocked readers of missing ranges fail with
    // IoError ("disconnected"); true: hydration resumes where it was (re-requesting what was lost).
    void setConnected(bool connected);
    // Ends the transfer: state Failed, blocked readers fail, staging directory removed (unmount any lazy mount
    // first). Returns the Cancel to send.
    Cancel cancel(std::string reason);
    Cancel cancelMessage() const;
    // NOTE: a Cancel RECEIVED through handle() fails the transfer but does not delete the staging directory
    // (a lazy mount may still sit on files/): the owner tears its mount down and then calls discard().

    State state() const;
    const std::string error() const;
    Progress progress() const;
    FileStatus fileStatus(std::uint32_t entry) const;
    bool waitComplete(std::chrono::milliseconds timeout) const;
    // Removes the staging directory (after a cancel this already happened).
    void discard();

private:
    struct File {
        std::uint32_t entry = 0;
        std::size_t index = 0;
        std::uint64_t size = 0;
        RangeSet have, asked;
        Sha256 sha;
        std::uint64_t hashed = 0;  // prefix hashed so far
        bool created = false, digestAsked = false, complete = false;
        std::uint64_t demandWaiters = 0;
    };
    struct Outstanding {
        std::uint32_t entry = 0;
        std::uint64_t offset = 0;
        std::uint32_t length = 0;
        Priority priority{};
    };

    Receiver(const Offer& offer, std::shared_ptr<StagingRoot> root, std::unique_ptr<StagedTransfer> staged,
             std::vector<std::string> local, ReceiverOptions options);
    Status setup();
    Status onData(const Data& d);
    Status onDigest(const DigestReply& d);
    void failLocked(std::string reason);
    void scheduleLocked(std::vector<Message>& out);
    bool requestLocked(File& f, std::uint64_t begin, std::uint64_t end, Priority p, std::vector<Message>* out);
    Status hashForwardLocked(File& f);
    void checkCompleteLocked();
    void notify();

    TransferId id_;
    Manifest manifest_;
    std::shared_ptr<StagingRoot> root_;
    std::unique_ptr<StagedTransfer> staged_;
    std::vector<std::string> local_;
    ReceiverOptions options_;

    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    State state_ = State::Receiving;
    std::string error_;
    bool accepted_ = false, completeSent_ = false, cancelSent_ = false, connected_ = true, speculative_ = false;
    std::map<std::uint32_t, File> files_;  // file entries by id
    std::vector<std::uint32_t> order_;     // background order
    std::map<std::uint32_t, Outstanding> outstanding_;
    std::vector<ReadRequest> demandQueue_;
    std::uint32_t nextReq_ = 1;
    std::uint64_t backgroundInFlight_ = 0, speculativeAsked_ = 0;
    std::uint32_t demandInFlight_ = 0;
    Progress progress_;
};

}  // namespace remotewm::transfer
