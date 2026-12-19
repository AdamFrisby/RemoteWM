// Abstract frame source consumed by RemoteSurfaceItem (design §21.3, §24.3).
// Plain C++ (no Qt) so the shared-memory ring reader in libs/frame can implement it directly.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>

#include "remotewm/base/shared_texture.h"

namespace remotewm::render {

struct DirtyRect {
    std::int32_t x = 0, y = 0, w = 0, h = 0;
};

enum class PixelFormat : std::uint8_t {
    Bgrx8888,  // 4 bytes/pixel, byte order B,G,R,X (alpha ignored)
};

// A borrowed view of the newest complete frame. Valid only between acquireLatest() and release().
struct FrameView {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;  // bytes addressable from data
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;  // bytes per row
    PixelFormat format = PixelFormat::Bgrx8888;
    std::uint64_t sequence = 0;           // monotonically increasing per presented frame
    std::int64_t timestampUs = 0;         // producer capture time, steady clock microseconds
    std::span<const DirtyRect> dirty;     // regions changed since the base sequence; empty => whole frame
    std::uint64_t dirtyBaseSequence = 0;  // sequence `dirty` is relative to; 0 => sequence-1
    bool popupAlpha = false;              // BGRA ring, used only at the perimeter of a popup
    SharedTexture texture{};
};

struct CursorState {
    bool known = false;  // false => cursor is embedded in the framebuffer (do not draw a second one, §13.3)
    bool visible = false;
    bool hidden = false;        // the remote explicitly hid its cursor (show none locally either)
    std::int32_t x = 0, y = 0;  // position in remote framebuffer pixels
    std::int32_t hotspotX = 0, hotspotY = 0;
    std::uint32_t width = 0, height = 0;  // shape; 0 => consumer draws a default arrow
    const std::uint8_t* bgra = nullptr;   // premultiplied BGRA, width*height*4 bytes, may be null
    std::uint64_t shapeSequence = 0;
};

class IFrameSource {
public:
    virtual ~IFrameSource() = default;
    // Newest frame, or nullopt if none has been produced yet. Must be paired with release().
    // Called on the GUI thread. Everything in the returned view is untrusted and is validated by the consumer.
    virtual std::optional<FrameView> acquireLatest() = 0;
    virtual void release() = 0;
    virtual void acknowledgeTexture(std::uint64_t) {}
    virtual CursorState cursor() const { return {}; }
    // Invoked (from any thread) whenever a new frame or cursor state is available. One callback per source;
    // FrameSourceRegistry fans it out to all consumers.
    virtual void setWakeCallback(std::function<void()> cb) = 0;
};

// Limits applied to worker-provided metadata before anything is dereferenced.
inline constexpr std::uint32_t kMaxFrameDimension = 16384;

// Returns true when the view is internally consistent and every row lies inside [data, data+size).
bool validateFrame(const FrameView& view, std::string* why = nullptr);
// Clamps a dirty rect to the frame; nullopt when empty / fully outside / nonsensical.
std::optional<DirtyRect> clampDirtyRect(const DirtyRect& r, std::uint32_t width, std::uint32_t height);

// Apply to a validated, clipped run of BGRA pixels. dest points at the first pixel in the run.
void constrainPopupAlpha(std::uint8_t* dest, int start, int count, int y, int width, int height);

}  // namespace remotewm::render
