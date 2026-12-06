#include "remotewm/stream/parallel.h"

#include <cstdint>

namespace remotewm::stream {

ParallelFor::ParallelFor(std::size_t threads) {
    for (std::size_t i = 1; i < threads; ++i)
        workers_.emplace_back([this] { loop(); });
}

ParallelFor::~ParallelFor() {
    {
        std::lock_guard lk(m_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : workers_)
        t.join();
}

void ParallelFor::loop() {
    std::uint64_t seen = 0;
    for (;;) {
        std::unique_lock lk(m_);
        cv_.wait(lk, [&] { return stop_ || generation_ != seen; });
        if (stop_)
            return;
        seen = generation_;
        while (next_ < n_) {
            const std::size_t i = next_++;
            const auto* fn = fn_;
            lk.unlock();
            (*fn)(i);
            lk.lock();
            if (++finished_ == n_)
                done_.notify_all();
        }
    }
}

void ParallelFor::run(std::size_t n, const std::function<void(std::size_t)>& fn) {
    if (n == 0)
        return;
    if (workers_.empty() || n == 1) {
        for (std::size_t i = 0; i < n; ++i)
            fn(i);
        return;
    }
    std::unique_lock lk(m_);
    fn_ = &fn;
    n_ = n;
    next_ = 0;
    finished_ = 0;
    ++generation_;
    cv_.notify_all();
    while (next_ < n_) {
        const std::size_t i = next_++;
        lk.unlock();
        fn(i);
        lk.lock();
        if (++finished_ == n_)
            done_.notify_all();
    }
    done_.wait(lk, [&] { return finished_ == n_; });
    fn_ = nullptr;
    n_ = 0;
}

}  // namespace remotewm::stream
