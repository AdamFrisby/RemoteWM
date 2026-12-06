// Tiny persistent worker pool for data-parallel loops (colour conversion, tile compression).
#pragma once
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace remotewm::stream {

class ParallelFor {
public:
    explicit ParallelFor(std::size_t threads);
    ~ParallelFor();
    ParallelFor(const ParallelFor&) = delete;
    ParallelFor& operator=(const ParallelFor&) = delete;
    // Calls fn(i) for every i in [0, n), spread over the pool and the calling thread; returns when all are done.
    void run(std::size_t n, const std::function<void(std::size_t)>& fn);
    std::size_t threads() const noexcept { return workers_.size() + 1; }

private:
    void loop();
    std::vector<std::thread> workers_;
    std::mutex m_;
    std::condition_variable cv_, done_;
    const std::function<void(std::size_t)>* fn_ = nullptr;
    std::size_t n_ = 0, next_ = 0, finished_ = 0;
    std::uint64_t generation_ = 0;
    bool stop_ = false;
};

}  // namespace remotewm::stream
