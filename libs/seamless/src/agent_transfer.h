// Private: the dedicated transfer connection of AgentClient (protocol v4, ADR 0012). One worker thread, its own
// socket to the same agent endpoint ("role":"transfer"), connected on demand while transfers exist.
#pragma once
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "remotewm/seamless/agent_client.h"

namespace remotewm::seamless::detail {

class TransferLink {
public:
    TransferLink(AgentEndpoint endpoint, AgentClientOptions options, std::function<void(AgentClientEvent)> emit,
                 bool inBand = false);
    ~TransferLink();

    Result<transfer::TransferId> offer(transfer::Manifest manifest, std::shared_ptr<transfer::FileSource> source,
                                       bool speculative);
    Status pull(const transfer::TransferId& id, std::shared_ptr<transfer::StagingRoot> root,
                transfer::ReceiverOptions options);
    Status cancel(const transfer::TransferId& id, const std::string& reason);
    std::shared_ptr<transfer::Receiver> receiver(const transfer::TransferId& id) const;
    bool connected() const;
    void stop();
    // The control socket is the only connection through a single-use Host tunnel.
    bool pump(std::string& output);
    bool receive(std::string_view payload);

private:
    struct Outgoing {
        std::unique_ptr<transfer::Sender> sender;
        bool speculative = false;
        bool announced = false;
        transfer::Progress last{};
    };
    struct Incoming {
        std::shared_ptr<transfer::StagingRoot> root;
        transfer::ReceiverOptions options;
        std::shared_ptr<transfer::Receiver> receiver;  // null until the agent's Offer arrived
        bool pullSent = false;
        transfer::Progress last{};
    };
    void produceLocked(std::string& outbuf, std::size_t outOff);
    void run();
    bool session(int fd);  // true when the agent acknowledged the transfer connection
    int connectOnce(Error& why);
    void wake();
    bool hasWorkLocked() const;
    void dispatchLocked(const transfer::Message& m);
    void flushEvents();
    void emitProgressLocked(bool force);
    void reapLocked();

    AgentEndpoint endpoint_;
    AgentClientOptions options_;
    std::function<void(AgentClientEvent)> emit_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::map<transfer::TransferId, Outgoing> out_;
    std::map<transfer::TransferId, Incoming> in_;
    std::string control_;                    // queued control messages (binary, already framed)
    std::vector<AgentClientEvent> pending_;  // emitted without the lock held
    bool stopping_ = false, connected_ = false;
    std::uint64_t lastProgressMs_ = 0;
    int wakeFd_ = -1;  // owned by the holder captured in wake_ (receivers may outlive the link)
    std::function<void()> wake_;
    std::thread thread_;
};

}  // namespace remotewm::seamless::detail
