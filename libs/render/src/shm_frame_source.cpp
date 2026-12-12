#include "remotewm/render/shm_frame_source.h"

#include "remotewm/frame/frame_ring.h"

namespace remotewm::render {

struct ShmFrameSource::Impl {
    std::optional<frame::FrameRingReader> reader;
    std::optional<frame::FrameView> held;
    std::vector<DirtyRect> dirty;
    std::uint64_t previousSequence = 0;
};

ShmFrameSource::ShmFrameSource() : m(std::make_unique<Impl>()) {}
void ShmFrameSource::acknowledgeTexture(std::uint64_t sequence) {
    if (m->reader)
        m->reader->acknowledgeTexture(sequence);
}

ShmFrameSource::~ShmFrameSource() {
    if (m->reader)
        m->reader->release();
}

std::shared_ptr<ShmFrameSource> ShmFrameSource::open(const std::string& shmName, std::string* error) {
    if (!frame::isValidRingName(shmName)) {
        if (error)
            *error = "invalid ring name";
        return nullptr;
    }
    auto reader = frame::FrameRingReader::open(shmName);
    if (!reader) {
        if (error)
            *error = reader.error().message;
        return nullptr;
    }
    std::shared_ptr<ShmFrameSource> s(new ShmFrameSource());
    s->m->reader.emplace(std::move(*reader));
    s->m_name = shmName;
    return s;
}

std::shared_ptr<ShmFrameSource> ShmFrameSource::openFd(int fd, std::string* error) {
    auto reader = frame::FrameRingReader::openFd(fd);  // closes fd on every path
    if (!reader) {
        if (error)
            *error = reader.error().message;
        return nullptr;
    }
    std::shared_ptr<ShmFrameSource> s(new ShmFrameSource());
    s->m->reader.emplace(std::move(*reader));
    return s;  // m_name stays empty: identity is the surface id + generation
}

std::uint32_t ShmFrameSource::width() const {
    return m->reader ? m->reader->geometry().width : 0;
}
std::uint32_t ShmFrameSource::height() const {
    return m->reader ? m->reader->geometry().height : 0;
}
std::uint64_t ShmFrameSource::publishedFrame() const {
    return m->reader ? m->reader->publishedFrame() : 0;
}

std::optional<FrameView> ShmFrameSource::acquireLatest() {
    if (!m->reader)
        return std::nullopt;
    if (auto fresh = m->reader->acquireLatest(frame::AcquireMode::NewOnly)) {
        m->previousSequence = m->held ? m->held->sequence : 0;
        m->dirty.clear();
        if (!fresh->full)
            for (const auto& r : fresh->dirtyRects)
                m->dirty.push_back({static_cast<std::int32_t>(r.x), static_cast<std::int32_t>(r.y),
                                    static_cast<std::int32_t>(r.width), static_cast<std::int32_t>(r.height)});
        if (fresh->full)
            m->previousSequence = 0;
        m->held = std::move(*fresh);
    }
    if (!m->held)
        return std::nullopt;
    if (!m->reader->stillValid()) {  // writer violated the protocol: drop it and force a full upload next time
        m->reader->release();
        m->reader->invalidateDamageHistory();
        m->held.reset();
        return std::nullopt;
    }
    const frame::FrameView& h = *m->held;
    FrameView v;
    v.texture = h.texture;
    v.data = reinterpret_cast<const std::uint8_t*>(h.pixels.data());
    v.size = h.pixels.size();
    v.width = h.width;
    v.height = h.height;
    v.stride = h.stride;
    v.format = PixelFormat::Bgrx8888;
    v.popupAlpha = h.format == frame::PixelFormat::Bgra8888;
    v.sequence = h.sequence;
    v.timestampUs = static_cast<std::int64_t>(h.timestampNs / 1000);
    if (m->previousSequence != 0 && !m->dirty.empty()) {
        v.dirty = m->dirty;
        v.dirtyBaseSequence = m->previousSequence;
    }
    return v;
}

void ShmFrameSource::setCursorPosition(int x, int y, bool visible) {
    m_cursor.known = true;
    m_cursor.visible = visible;
    m_cursor.x = x;
    m_cursor.y = y;
    if (m_wake)
        m_wake();
}

void ShmFrameSource::setCursorShape(std::uint32_t w, std::uint32_t h, std::int32_t hotX, std::int32_t hotY,
                                    const std::string& bgra) {
    if (w == 0 || h == 0 || w > 256 || h > 256 || bgra.size() != std::size_t{w} * h * 4)
        return;  // ignore malformed shapes
    m_cursorPixels.assign(bgra.begin(), bgra.end());
    m_cursor.known = true;
    m_cursor.width = w;
    m_cursor.height = h;
    m_cursor.hotspotX = hotX;
    m_cursor.hotspotY = hotY;
    m_cursor.bgra = m_cursorPixels.data();
    m_cursor.hidden = false;
    ++m_cursor.shapeSequence;
    if (m_wake)
        m_wake();
}

void ShmFrameSource::setCursorHidden(bool hidden) {
    m_cursor.known = true;
    m_cursor.hidden = hidden;
    if (hidden)
        m_cursor.visible = false;
    ++m_cursor.shapeSequence;
    if (m_wake)
        m_wake();
}

void ShmFrameSource::setCursorDefault() {
    m_cursorPixels.clear();
    m_cursor.known = true;
    m_cursor.hidden = false;
    m_cursor.width = m_cursor.height = 0;
    m_cursor.hotspotX = m_cursor.hotspotY = 0;
    m_cursor.bgra = nullptr;
    ++m_cursor.shapeSequence;
    if (m_wake)
        m_wake();
}

void ShmFrameSource::clearCursor() {
    m_cursor = CursorState{};
    m_cursorPixels.clear();
    if (m_wake)
        m_wake();
}

}  // namespace remotewm::render
