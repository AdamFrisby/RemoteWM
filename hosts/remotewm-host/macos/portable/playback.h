#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

namespace remotewm::host::mac {

// Called under the stream lock. Keep at most 50 ms of stereo 48 kHz PCM.
class PlaybackBuffer {
public:
    static constexpr std::size_t maxFrames = 2400;

    bool append(std::size_t frames, std::span<const float> first, std::span<const float> second = {}) {
        if (frames == 0 || frames > 48000 || first.size() != frames * (second.empty() ? 2 : 1) ||
            (!second.empty() && second.size() != frames)) return false;
        const auto count = std::min(frames, maxFrames);
        if (data_.size() + count * 4 > maxFrames * 4)
            data_.erase(0, data_.size() + count * 4 - maxFrames * 4);
        for (auto i = frames - count; i < frames; ++i) {
            sample(second.empty() ? first[2 * i] : first[i]);
            sample(second.empty() ? first[2 * i + 1] : second[i]);
        }
        return true;
    }

    std::string take() { return std::exchange(data_, {}); }

private:
    void sample(float f) {
        const auto value = std::isfinite(f) ? std::clamp(f * 32768.f, -32768.f, 32767.f) : 0.f;
        const auto bits = static_cast<std::uint16_t>(static_cast<std::int16_t>(value));
        data_.push_back(static_cast<char>(bits & 255));
        data_.push_back(static_cast<char>(bits >> 8));
    }
    std::string data_;
};

}  // namespace remotewm::host::mac
