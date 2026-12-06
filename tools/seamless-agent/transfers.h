// Agent side of protocol v4 transfers (ADR 0012): incoming transfers (controller -> this desktop) staged under
// ~/.cache/remotewm-host/drops/<id> and optionally exposed through a lazy FUSE mount, and outgoing transfers
// (drag-out: files of this desktop -> controller) served from descriptors opened when the drag was caught.
//
// Transfers are global to the agent and BOUND to the connection that last sent a message for them; when that
// connection goes away incoming transfers are marked disconnected (blocked lazy reads fail with EIO) and
// outgoing ones drop their queued answers; a new transfer connection resumes them (re-Offer / Pull).
// Unfinished transfers without a connection expire after kOrphanTimeoutMs; staged transfers expire after
// kStagingMaxAge (ADR default 24 h) and are removed by the periodic cleanup.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "lazy_fs.h"
#include "remotewm/transfer/lazy_tree.h"
#include "remotewm/transfer/receiver.h"
#include "remotewm/transfer/sender.h"

namespace remotewm::agent {

class TransferHub {
public:
    static constexpr std::uint64_t kOrphanTimeoutMs = 10 * 60 * 1000;
    static constexpr std::int64_t kStagingMaxAgeSeconds = 24 * 3600;

    // stagingRoot: absolute path ("" = $XDG_CACHE_HOME or ~/.cache + /remotewm-host/drops).
    explicit TransferHub(std::string stagingRoot = {});
    ~TransferHub();

    bool available() const noexcept { return root_ != nullptr; }
    const std::string& unavailableReason() const noexcept { return why_; }
    bool lazyAvailable() const noexcept { return lazy_; }
    const std::string& stagingRoot() const noexcept { return rootPath_; }
    // Becomes readable when a receiver has new work (demand reads from FUSE threads); part of the poll set.
    int wakeFd() const noexcept { return wakeFd_; }
    void drainWake();

    // One decoded transfer message from connection `client`.
    void handle(int client, const transfer::Message& message);
    // Appends framed transfer messages for `client` to `out` until about `budget` bytes were added.
    void produce(int client, std::string& out, std::size_t budget);
    bool hasOutput(int client) const;
    void clientGone(int client);

    // --- incoming (drop into this desktop) ---
    std::shared_ptr<transfer::Receiver> incoming(const transfer::TransferId& id) const;
    // Paths to hand to a drop target: inside the lazy mount when the transfer is not complete yet (mounting it
    // on first use), else the staged files. Empty + error token when that is not possible right now
    // ("not_staged": no lazy mount and not complete yet).
    std::vector<std::string> dropPaths(const transfer::TransferId& id, std::string& error);
    // Called with (id, ok) whenever an incoming transfer finishes (complete or failed).
    void onIncomingFinished(std::function<void(const transfer::TransferId&, bool)> f) {
        incomingFinished_ = std::move(f);
    }

    // --- outgoing (drag-out from this desktop) ---
    transfer::TransferId addOutgoing(transfer::LocalManifest local, std::shared_ptr<transfer::FileSource> source);
    bool hasOutgoing(const transfer::TransferId& id) const { return out_.contains(id); }

    // Housekeeping: expiry, finished lazy mounts, staging cleanup. Returns ms until it wants to run again.
    int tick(std::uint64_t nowMs);

private:
    struct In {
        std::shared_ptr<transfer::Receiver> receiver;
        std::shared_ptr<transfer::LazyTree> tree;
        std::unique_ptr<LazyMount> mount;
        int client = 0;  // bound connection (0 = none)
        std::uint64_t unboundSince = 0;
        bool finishedReported = false;
    };
    struct Out {
        std::unique_ptr<transfer::Sender> sender;
        int client = 0;
        std::uint64_t unboundSince = 0;
        std::uint64_t created = 0;
    };
    void sendTo(int client, const transfer::Message& m);
    void finishIncoming(const transfer::TransferId& id, In& in);

    std::string rootPath_, why_;
    std::shared_ptr<transfer::StagingRoot> root_;
    bool lazy_ = false;
    int wakeFd_ = -1;
    std::shared_ptr<int> wakeHolder_;
    std::map<transfer::TransferId, In> in_;
    std::map<transfer::TransferId, Out> out_;
    std::map<int, std::string> control_;                // per connection: framed messages to send first
    std::vector<std::unique_ptr<LazyMount>> detached_;  // waiting for applications to close their files
    std::function<void(const transfer::TransferId&, bool)> incomingFinished_;
    std::uint64_t nextCleanupMs_ = 0;
};

}  // namespace remotewm::agent
