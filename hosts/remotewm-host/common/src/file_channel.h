#pragma once

#include <chrono>
#include <map>
#include <optional>

#include "remotewm/host/backend.h"
#include "remotewm/seamless/frame_codec.h"
#include "remotewm/seamless/protocol.h"
#include "remotewm/transfer/receiver.h"
#include "remotewm/transfer/sender.h"

namespace remotewm::host {

// One channel per negotiated controller. Transfer ids never cross connections, even on reconnect.
// Only the local drag target supplies source paths. A remote peer can request ranges by entry id.
class FileChannel {
public:
    explicit FileChannel(std::shared_ptr<transfer::StagingRoot> root) : root_(std::move(root)) {}
    ~FileChannel();
    bool receive(const std::string& payload);
    std::string request(const seamless::Request& req, HostBackend& backend, const seamless::RemoteWindow* window);
    std::string produce(HostBackend& backend, const std::map<seamless::RemoteWindowId, seamless::RemoteWindow>& windows);
    bool active() const { return !incoming_.empty() || sender_ || !reply_.empty(); }

private:
    using Clock = std::chrono::steady_clock;
    struct Incoming {
        std::shared_ptr<transfer::Receiver> receiver;
        std::optional<seamless::Request> drop;
        Clock::time_point activity = Clock::now();
    };
    void send(const transfer::Message& msg);
    std::shared_ptr<transfer::StagingRoot> root_;
    std::map<transfer::TransferId, Incoming> incoming_;
    std::optional<transfer::Sender> sender_;
    transfer::TransferId sourceId_{};
    Clock::time_point sourceActivity_{};
    std::string reply_;
};

}  // namespace remotewm::host
