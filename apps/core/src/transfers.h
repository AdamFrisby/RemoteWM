// File drag and drop, core orchestration (ADR 0012 phase 2). Private to transfers.cpp and its tests.
//
// A transfer is a first-class core object (v1::Transfer): one drag of files from a source (this computer or a
// remote window) to a target (a remote window or this computer). Core decides policy BEFORE any byte moves
// (shield / lock, view-only, VNC, trust zones with a confirmation, limits), writes the audit record (counts and
// bytes, never names), opens the local files itself (the shell only names them), and drives the mechanism:
//
//   agent_drop / agent_lazy_drop  tier 1 agent: AgentClient::offerFiles (speculative on hover) + drop
//   rdp_paste / rdp_clipboard     tier 0 RDP: cliprdr file list served from descriptors core passes to the worker,
//                                 then click + Ctrl+V at the drop point ("drop by paste") unless disabled
//   agent_drag_out                tier 1 agent -> $XDG_CACHE_HOME/remotewm/drops/<id>/files (the shell's QDrag)
//   rdp_clipboard_in              RDP server clipboard files -> the same local staging (on the user's request)
//   relay                         remote A -> remote B: B's reads are served from A's receiver (on demand)
#pragma once
// agent_client.h declares a member named `emit`; it must precede every Qt header.
#include <QTimer>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core_api.pb.h"
#include "remotewm/seamless/agent_client.h"
#include "remotewm/transfer/manifest.h"
#include "remotewm/transfer/receiver.h"
#include "remotewm/transfer/sender.h"
#include "remotewm/transfer/staging.h"
#include "worker_control.pb.h"

namespace remotewm::core {

// Serves a relay target's reads from the source transfer's receiver (blocking until the range arrived from
// the source endpoint; demand reads jump the source's queue). Called on the target AgentClient's transfer thread.
class RelaySource final : public transfer::FileSource {
public:
    explicit RelaySource(std::shared_ptr<transfer::Receiver> source) : source_(std::move(source)) {}
    Status read(const transfer::Entry& entry, std::uint64_t offset, std::span<std::uint8_t> out) override;

private:
    std::shared_ptr<transfer::Receiver> source_;
};

// Remote -> controller over RDP: plays the SENDER side of a transfer::Receiver. ReadRequests become
// RemoteFileRead messages to the worker (cliprdr FileContentsRequest RANGE); the digest the receiver asks for
// is computed here over the bytes as they arrived (cliprdr has no hashes), so it guards the staging, not the wire.
struct RdpPull {
    std::string listId;                                   // RemoteFileList.list_id
    std::map<std::uint32_t, std::uint32_t> entryToIndex;  // manifest entry id -> cliprdr lindex
    struct Outstanding {
        transfer::ReadRequest read;
    };
    std::map<std::uint64_t, Outstanding> outstanding;  // worker request id -> receiver read
    std::uint64_t nextReq = 1;
    struct Hash {
        transfer::Sha256 sha;
        std::uint64_t upTo = 0;                                    // contiguous prefix hashed
        std::map<std::uint64_t, std::vector<std::uint8_t>> early;  // out-of-order chunks (bounded by the window)
        bool digestWanted = false;
    };
    std::map<std::uint32_t, Hash> hashes;
};

struct TransferRt {
    enum class Kind { AgentDrop, RdpPaste, AgentDragOut, RdpIn, Relay };
    transfer::TransferId id;
    transfer::TransferId wire;  // id on the agent / worker wire (the agent assigns it for offers and drag-outs)
    std::string key;            // 16 bytes
    Kind kind = Kind::AgentDrop;
    bool viaAgent = false;                     // the endpoint side is a tier 1 agent (else the RDP worker)
    v1::Transfer t;                            // published form
    std::string sourceSession, targetSession;  // session keys ("" = this computer)
    std::string sourceEndpoint, targetEndpoint;
    qint64 createdMs = 0;  // core uptime

    // ---- local / relay source
    transfer::Manifest manifest;
    std::vector<std::string> localPaths;                 // TO_REMOTE from this computer: index-aligned with manifest
    std::shared_ptr<transfer::FileSource> source;        // what the agent target reads (FdFileSource / RelaySource)
    std::map<std::uint32_t, transfer::UniqueFd> rdpFds;  // RDP target: entry id -> descriptor (opened at drag time)
    bool held = false;          // policy decided "ask first": nothing is offered until confirmed
    bool offered = false;       // the agent / worker has the manifest
    bool speculative = false;   // offered as speculative (hover)
    bool dropWanted = false;    // a drop / paste was asked for
    bool dropDone = false;      // the target application has the files (drop injected / paste sent)
    bool hydrated = false;      // the receiving side has every byte (verified)
    std::uint64_t dropReq = 0;  // agent request id of the drop
    std::string autoPaste;      // "" | on | off (StartTransferRequest.auto_paste)

    // ---- from a remote
    std::shared_ptr<transfer::Receiver> receiver;  // FROM_REMOTE: live receiver (lazy reads for relays)
    std::unique_ptr<RdpPull> pull;                 // rdp_clipboard_in
    std::uint64_t dragReq = 0;                     // agent request id of drag_out
    bool dragEnded = false;
    bool relayOnly = false;            // the local drop went to another remote window: drop staging after
    std::set<std::string> dependents;  // RELAY transfers reading from this one

    // ---- relay
    std::string relaySource;           // key of the FROM_REMOTE transfer it reads from
    bool relayWaitsForSource = false;  // RDP target: starts once the source is staged
    bool waitReceiver = false;         // agent target: starts once the source's receiver exists

    // ---- policy / bookkeeping
    qint64 confirmDeadlineMs = 0;
    qint64 linkDownSinceMs = 0;  // the agent connection carrying this transfer is down since (core uptime; 0 = up)
    bool startAudited = false, endAudited = false;
    qint64 rateAtMs = 0;
    std::uint64_t rateBytes = 0;
    double rate = 0;
    qint64 lastPublishMs = 0;
    bool finished() const {
        const auto s = t.state();
        return s == v1::TRANSFER_STATE_COMPLETE || s == v1::TRANSFER_STATE_FAILED ||
               s == v1::TRANSFER_STATE_CANCELLED || s == v1::TRANSFER_STATE_REFUSED;
    }
};

struct TransferHub {
    std::map<std::string, std::unique_ptr<TransferRt>> items;  // by key
    std::deque<std::string> finishedOrder;                     // retention of finished transfers (oldest first)
    std::shared_ptr<transfer::StagingRoot> drops;              // $XDG_CACHE_HOME/remotewm/drops
    std::string dropsError;
    QTimer* timer = nullptr;
    qint64 lastCleanupMs = -1;
    // Deferred DragOutRequest answers, by session key + agent request id.
    struct PendingDragOut {
        std::uint64_t clientSerial = 0, requestId = 0;
        std::string sessionKey;
        std::uint64_t window = 0;
        qint64 deadlineMs = 0;
        std::uint32_t buttons = 0;
    };
    std::map<std::pair<std::string, std::uint64_t>, PendingDragOut> dragOuts;
    std::map<std::string, std::string> rdpOffered;  // session key -> key of its OFFERED rdp_clipboard_in transfer
};

}  // namespace remotewm::core
