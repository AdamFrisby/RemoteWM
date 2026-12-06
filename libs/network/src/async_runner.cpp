#include "remotewm/network/async_runner.h"

#include <algorithm>

namespace remotewm::network {

AsyncRunner::AsyncRunner(std::size_t threads, std::size_t maxQueued) : maxQueued_(std::max<std::size_t>(1, maxQueued)) {
    threads = std::clamp<std::size_t>(threads, 1, 16);
    threads_.reserve(threads);
    for (std::size_t i = 0; i < threads; ++i)
        threads_.emplace_back([this] { workerLoop(); });
}

AsyncRunner::~AsyncRunner() {
    shutdown();
}

Status AsyncRunner::post(std::function<void()> task) {
    if (!task)
        return fail(ErrorCode::InvalidArgument, "empty task");
    {
        std::lock_guard lock(mutex_);
        if (stopping_)
            return fail(ErrorCode::Cancelled, "runner is shut down");
        if (queue_.size() >= maxQueued_)
            return fail(ErrorCode::ResourceExhausted, "runner queue is full");
        queue_.push_back(std::move(task));
    }
    cv_.notify_one();
    return {};
}

void AsyncRunner::shutdown() {
    {
        std::lock_guard lock(mutex_);
        if (stopping_ && threads_.empty())
            return;
        stopping_ = true;
        queue_.clear();
    }
    cv_.notify_all();
    for (auto& t : threads_)
        if (t.joinable())
            t.join();
    threads_.clear();
}

std::size_t AsyncRunner::pending() const {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

void AsyncRunner::workerLoop() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_)
                return;
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        task();
    }
}

Status probeAsync(AsyncRunner& runner, std::string host, std::uint16_t port, ProbeOptions options,
                  std::function<void(Result<ProbeResult>)> done) {
    if (!done)
        return fail(ErrorCode::InvalidArgument, "missing completion callback");
    return runner.post(
        [host = std::move(host), port, options, done = std::move(done)] { done(tcpProbe(host, port, options)); });
}

}  // namespace remotewm::network
