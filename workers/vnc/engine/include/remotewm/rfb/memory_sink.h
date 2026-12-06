// Simple heap-backed IFrameSink for tools, tests and fuzzing. Thread-safe snapshots of the
// last completed frame; the live buffer itself is only touched by the engine thread.
#pragma once
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "remotewm/rfb/types.h"

namespace remotewm::rfb {

class MemoryFrameSink : public IFrameSink {
public:
    struct Snapshot {
        std::uint16_t width = 0, height = 0;
        std::vector<Bgra> pixels;
        std::uint64_t frames = 0, damageRects = 0, bells = 0, resizes = 0, cursors = 0;
        std::string cutText, name;
        CursorShape cursor;
        Bgra at(std::uint32_t x, std::uint32_t y) const { return pixels[static_cast<std::size_t>(y) * width + x]; }
    };

    explicit MemoryFrameSink(bool keepSnapshots = true) : keep_(keepSnapshots) {}

    FrameBufferView resize(std::uint16_t w, std::uint16_t h) override {
        live_.assign(static_cast<std::size_t>(w) * h, 0xFF000000u);
        std::lock_guard lock(mu_);
        w_ = w;
        h_ = h;
        ++snap_.resizes;
        cv_.notify_all();
        return {reinterpret_cast<std::uint8_t*>(live_.data()), static_cast<std::size_t>(w) * 4};
    }
    void damage(const Rect&) override { ++pendingDamage_; }
    void frameComplete() override {
        std::lock_guard lock(mu_);
        if (keep_) {
            snap_.pixels = live_;
            snap_.width = w_;
            snap_.height = h_;
        }
        ++snap_.frames;
        snap_.damageRects += pendingDamage_;
        pendingDamage_ = 0;
        cv_.notify_all();
    }
    void cursor(const CursorShape& c) override {
        std::lock_guard lock(mu_);
        snap_.cursor = c;
        ++snap_.cursors;
        cv_.notify_all();
    }
    void bell() override {
        std::lock_guard lock(mu_);
        ++snap_.bells;
        cv_.notify_all();
    }
    void serverCutText(const std::string& t) override {
        std::lock_guard lock(mu_);
        snap_.cutText = t;
        cv_.notify_all();
    }
    void desktopName(const std::string& n) override {
        std::lock_guard lock(mu_);
        snap_.name = n;
    }

    Snapshot snapshot() const {
        std::lock_guard lock(mu_);
        return snap_;
    }
    // Wait until pred(snapshot) holds; returns false on timeout.
    template <typename Pred>
    bool waitFor(Pred pred, std::chrono::milliseconds timeout) const {
        std::unique_lock lock(mu_);
        return cv_.wait_for(lock, timeout, [&] { return pred(snap_); });
    }
    const std::vector<Bgra>& live() const { return live_; }  // engine thread / single-threaded use only

private:
    bool keep_;
    std::vector<Bgra> live_;
    std::uint64_t pendingDamage_ = 0;
    mutable std::mutex mu_;
    mutable std::condition_variable cv_;
    std::uint16_t w_ = 0, h_ = 0;
    Snapshot snap_;
};

}  // namespace remotewm::rfb
