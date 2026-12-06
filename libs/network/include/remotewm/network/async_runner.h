// Small bounded thread pool so blocking network helpers (probe, wake burst, relay RPC)
// never run on the core event loop (design §20.4). Completion callbacks run on a pool
// thread; marshal back to your loop yourself.
#pragma once
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/network/probe.h"

namespace remotewm::network {

class AsyncRunner {
public:
    explicit AsyncRunner(std::size_t threads = 2, std::size_t maxQueued = 256);
    ~AsyncRunner();  // drains nothing: pending tasks are dropped, running tasks are joined
    AsyncRunner(const AsyncRunner&) = delete;
    AsyncRunner& operator=(const AsyncRunner&) = delete;

    // ResourceExhausted if the queue is full, Cancelled after shutdown().
    Status post(std::function<void()> task);
    void shutdown();
    std::size_t pending() const;

private:
    void workerLoop();
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> threads_;
    std::size_t maxQueued_;
    bool stopping_ = false;
};

Status probeAsync(AsyncRunner& runner, std::string host, std::uint16_t port, ProbeOptions options,
                  std::function<void(Result<ProbeResult>)> done);

}  // namespace remotewm::network
