#pragma once

#include <memory>

#include "remotewm/frame/frame_ring.h"
#include "remotewm/stream/codec.h"

namespace remotewm::stream {
// Owned by the decoder thread. One shareable output per frame-ring slot.
class SharedVideo {
public:
    SharedVideo();
    ~SharedVideo();
    void prepare(DecodeTarget& target, frame::FrameRingWriter& writer, bool preserve);
    SharedTexture texture() const { return texture_; }

private:
    struct State;
    std::unique_ptr<State> state_;
    frame::FrameRingWriter* writer_ = nullptr;
    SharedTexture texture_{};
    bool enabled_;
    bool publish(void* decoded, std::uintptr_t slice);
};
}  // namespace remotewm::stream
