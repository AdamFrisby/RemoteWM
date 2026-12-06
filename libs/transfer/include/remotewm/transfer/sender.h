// Sending side of a transfer (ADR 0012): serves the receiver's range reads from file descriptors that were
// opened when the manifest was made (drag time). It cannot read anything else: every read is checked against
// the manifest (entry exists, is a file, range within the DECLARED size) before it touches a descriptor.
//
// Transport-agnostic and single-threaded: the owner feeds incoming messages to handle() and pulls outgoing ones
// with next() whenever its transport has room (back-pressure is the owner's: e.g. only while the socket's
// output buffer is small). next() does at most one read of Limits::maxReadBytes, demand reads first.
#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "remotewm/base/result.h"
#include "remotewm/transfer/manifest.h"
#include "remotewm/transfer/messages.h"
#include "remotewm/transfer/staging.h"

namespace remotewm::transfer {

// Content of the files of one manifest. Implementations must only ever read the listed files.
class FileSource {
public:
    virtual ~FileSource() = default;
    // Reads exactly out.size() bytes at `offset` (the Sender guarantees offset + size <= entry.size).
    // IoError with message "source_changed" when the file is now shorter than declared.
    virtual Status read(const Entry& entry, std::uint64_t offset, std::span<std::uint8_t> out) = 0;
    // Called when the transfer ends: release descriptors.
    virtual void close() {}
};

// File descriptors per entry id. Phase 2: core opens the files the user dragged and passes the descriptors
// (adopt()); the RDP worker serves cliprdr FileContents from the same kind of object.
class FdFileSource final : public FileSource {
public:
    FdFileSource() = default;
    // Opens every file entry NOW (O_RDONLY | O_NOFOLLOW | O_CLOEXEC; fstat must still say regular file of the
    // declared size, else IoError "source_changed"). Raises RLIMIT_NOFILE's soft limit up to the hard limit
    // when the manifest needs more descriptors than currently allowed.
    static Result<std::shared_ptr<FdFileSource>> openAll(const LocalManifest& local);
    // Takes ownership of `fd` as the content of file entry `entry`.
    void adopt(std::uint32_t entry, UniqueFd fd);
    Status read(const Entry& entry, std::uint64_t offset, std::span<std::uint8_t> out) override;
    void close() override { fds_.clear(); }
    std::size_t size() const noexcept { return fds_.size(); }

private:
    std::map<std::uint32_t, UniqueFd> fds_;
};

struct SenderOptions {
    Limits limits{};
    std::size_t maxQueuedReads = 1024;  // further reads are answered ReadFailed "busy"
    int maxViolations = 16;             // bad_range answers before the transfer is failed
};

class Sender {
public:
    enum class State { Offered, Accepted, Complete, Cancelled, Failed };
    struct Stats {
        std::uint64_t bytesServed = 0, reads = 0, demandReads = 0;
        std::uint32_t digests = 0;
    };

    // `manifest` must be valid (validateManifest).
    Sender(TransferId id, Manifest manifest, std::shared_ptr<FileSource> source, SenderOptions options = {});
    ~Sender();

    const TransferId& id() const noexcept { return id_; }
    const Manifest& manifest() const noexcept { return manifest_; }
    Offer offer(bool speculative = false) const;

    // Incoming message of this transfer (Accept, ReadRequest, DigestRequest, Complete, Cancel, Pull).
    // ProtocolError when the peer violated the protocol badly enough to end the transfer (state Failed; send
    // cancelMessage()).
    Status handle(const Message& message);
    // Next outgoing message, if any: queued Offer (after Pull), then demand reads, then background reads and
    // digests in arrival order. Never more than one file read per call.
    std::optional<Message> next();
    bool pending() const noexcept;

    // The connection dropped: queued answers are discarded (the receiver re-requests what it still needs).
    void reset();
    // Ends the transfer from this side; returns the Cancel to send.
    Cancel cancel(std::string reason);
    Cancel cancelMessage() const;  // for a Failed transfer

    State state() const noexcept { return state_; }
    bool finished() const noexcept {
        return state_ == State::Complete || state_ == State::Cancelled || state_ == State::Failed;
    }
    const std::string& error() const noexcept { return error_; }
    Stats stats() const noexcept { return stats_; }

private:
    struct Job {
        ReadRequest read;
        bool digest = false;
        std::uint32_t entry = 0;
    };
    std::optional<Message> serve(const Job& job);
    std::optional<Message> digest(std::uint32_t entry);
    void finish(State s, std::string error = {});
    const Entry* entry(std::uint32_t id) const;

    TransferId id_;
    Manifest manifest_;
    std::map<std::uint32_t, std::size_t> index_;
    std::shared_ptr<FileSource> source_;
    SenderOptions options_;
    State state_ = State::Offered;
    std::string error_;
    std::deque<Job> demand_, background_;
    bool reoffer_ = false;
    int violations_ = 0;
    Stats stats_;
    // Running SHA-256 per file over the prefix served (or hashed) so far; gaps are read from the source when
    // the digest is requested.
    struct Hash {
        Sha256 sha;
        std::uint64_t upTo = 0;
    };
    std::map<std::uint32_t, Hash> hashes_;
};

}  // namespace remotewm::transfer
