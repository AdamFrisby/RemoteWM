// remotewm-frame-pattern: test producer/consumer for the shared-memory framebuffer ring (remotewm::frame).
//
//   remotewm-frame-pattern [--width W] [--height H] [--fps N] [--buffers 2|3] [--frames K] [--name /shm-name]
//       Creates a ring, prints its shm name on stdout (first line), then publishes an animated pattern
//       (colour bars + moving box + 7-segment frame counter) with partial dirty rects until SIGINT/SIGTERM
//       or K frames. The ring is unlinked on exit.
//
//   remotewm-frame-pattern --read /shm-name [--out frame.ppm] [--wait-ms T]
//       Opens the ring as a reader and dumps the latest frame as binary PPM (default: stdout).
//       NOTE: rings are single-reader; do not use --read on a ring another reader (the shell) is consuming.
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "remotewm/frame/frame_ring.h"

using namespace remotewm::frame;

namespace {

volatile sig_atomic_t gStop = 0;
void onSignal(int) {
    gStop = 1;
}

struct Canvas {
    std::span<std::byte> px;
    std::uint32_t width, height, stride;

    void fill(Rect r, std::uint32_t bgrx) const {
        r = clampRect(r, width, height);
        for (std::uint32_t y = r.y; y < r.y + r.height; ++y) {
            auto* row = reinterpret_cast<std::uint32_t*>(px.data() + std::size_t{y} * stride);
            std::fill(row + r.x, row + r.x + r.width, bgrx);
        }
    }
};

constexpr std::uint32_t rgb(std::uint32_t r, std::uint32_t g, std::uint32_t b) {
    return 0xFF000000u | (r << 16) | (g << 8) | b;  // little-endian BGRX
}

// Background: 8 colour bars with a vertical luminance ramp, restricted to `r`.
void paintBars(const Canvas& c, Rect r) {
    static constexpr std::uint32_t bars[8][3] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
                                                 {255, 0, 255},   {255, 0, 0},   {0, 0, 255},   {32, 32, 32}};
    r = clampRect(r, c.width, c.height);
    for (std::uint32_t y = r.y; y < r.y + r.height; ++y) {
        auto* row = reinterpret_cast<std::uint32_t*>(c.px.data() + std::size_t{y} * c.stride);
        const std::uint32_t shade = 128 + (127 * (c.height - 1 - y)) / std::max(1u, c.height - 1);
        for (std::uint32_t x = r.x; x < r.x + r.width; ++x) {
            const auto& b = bars[std::min<std::uint64_t>(7, std::uint64_t{x} * 8 / c.width)];
            row[x] = rgb(b[0] * shade / 255, b[1] * shade / 255, b[2] * shade / 255);
        }
    }
}

// 7-segment digits, scale s: each digit is 4s wide, 7s tall.
void paintDigit(const Canvas& c, std::uint32_t x, std::uint32_t y, std::uint32_t s, int digit, std::uint32_t colour) {
    static constexpr std::uint8_t seg[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
    const std::uint8_t m = seg[digit % 10];
    if (m & 0x01)
        c.fill({x, y, 4 * s, s}, colour);  // a top
    if (m & 0x02)
        c.fill({x + 3 * s, y, s, 4 * s}, colour);  // b upper right
    if (m & 0x04)
        c.fill({x + 3 * s, y + 3 * s, s, 4 * s}, colour);  // c lower right
    if (m & 0x08)
        c.fill({x, y + 6 * s, 4 * s, s}, colour);  // d bottom
    if (m & 0x10)
        c.fill({x, y + 3 * s, s, 4 * s}, colour);  // e lower left
    if (m & 0x20)
        c.fill({x, y, s, 4 * s}, colour);  // f upper left
    if (m & 0x40)
        c.fill({x, y + 3 * s, 4 * s, s}, colour);  // g middle
}

Rect boxAt(std::uint64_t frame, std::uint32_t w, std::uint32_t h, std::uint32_t size) {
    auto bounce = [](std::uint64_t t, std::uint32_t range) -> std::uint32_t {
        if (range == 0)
            return 0;
        const std::uint64_t p = t % (2ull * range);
        return static_cast<std::uint32_t>(p < range ? p : 2ull * range - p);
    };
    const std::uint32_t bw = std::min(size, w), bh = std::min(size, h);
    return {bounce(frame * 5, w - bw), bounce(frame * 3, h - bh), bw, bh};
}

int runWriter(std::uint32_t width, std::uint32_t height, double fps, std::uint32_t buffers, std::uint64_t maxFrames,
              std::string name) {
    if (name.empty())
        name = "/remotewm-pattern-" + std::to_string(::getpid());
    auto ring = FrameRingWriter::create(name, width, height, buffers);
    if (!ring) {
        std::fprintf(stderr, "remotewm-frame-pattern: create failed: %s\n", ring.error().message.c_str());
        return 1;
    }
    std::printf("%s\n", ring->name().c_str());
    std::fflush(stdout);
    std::fprintf(stderr, "remotewm-frame-pattern: %ux%u stride %u, %u buffers, %.1f fps\n", width, height,
                 ring->stride(), buffers, fps);

    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    const std::uint32_t scale = std::max(1u, std::min(width, height) / 120);
    const std::uint32_t digits = 8;
    const Rect counter = clampRect({4 * scale, 4 * scale, digits * 5 * scale + 2 * scale, 9 * scale}, width, height);
    const std::uint32_t boxSize = std::max(8u, std::min(width, height) / 6);
    const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(1.0 / std::max(fps, 0.1)));
    auto next = std::chrono::steady_clock::now();
    Rect prevBox{};

    for (std::uint64_t frame = 0; !gStop && (maxFrames == 0 || frame < maxFrames); ++frame) {
        Canvas c{ring->beginFrame(BeginMode::PreserveLatest), width, height, ring->stride()};
        std::vector<Rect> dirty;
        const bool first = frame == 0;
        if (first)
            paintBars(c, {0, 0, width, height});

        if (!prevBox.empty()) {  // erase the old box
            paintBars(c, prevBox);
            dirty.push_back(prevBox);
        }
        const Rect box = boxAt(frame, width, height, boxSize);
        c.fill(box, rgb(255, 128, 0));
        c.fill({box.x + box.width / 4, box.y + box.height / 4, box.width / 2, box.height / 2},
               (frame / 15) % 2 ? rgb(0, 0, 0) : rgb(255, 255, 255));
        dirty.push_back(box);
        prevBox = box;

        c.fill(counter, rgb(0, 0, 0));  // counter (drawn last so it stays readable)
        std::uint64_t v = frame;
        for (std::uint32_t d = 0; d < digits; ++d, v /= 10)
            paintDigit(c, counter.x + scale + (digits - 1 - d) * 5 * scale, counter.y + scale, scale,
                       static_cast<int>(v % 10), rgb(0, 255, 64));
        dirty.push_back(counter);

        PublishInfo info;
        info.cursorSequence = 0;
        if (auto st = ring->publish(dirty, first, info); !st) {
            std::fprintf(stderr, "remotewm-frame-pattern: publish failed: %s\n", st.error().message.c_str());
            return 1;
        }
        next += period;
        std::this_thread::sleep_until(next);
    }
    std::fprintf(stderr, "remotewm-frame-pattern: published %llu, acknowledged %llu, dropped %llu\n",
                 static_cast<unsigned long long>(ring->publishedFrame()),
                 static_cast<unsigned long long>(ring->acknowledgedFrame()),
                 static_cast<unsigned long long>(ring->droppedFrames()));
    return 0;
}

int runReader(const std::string& name, const std::string& out, int waitMs) {
    auto ring = FrameRingReader::open(name);
    if (!ring) {
        std::fprintf(stderr, "remotewm-frame-pattern: open failed: %s\n", ring.error().message.c_str());
        return 1;
    }
    std::optional<FrameView> view;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
    for (int attempt = 0; attempt < 3 && !view; ++attempt) {
        while (!(view = ring->acquireLatest(AcquireMode::AllowRepeat)) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (!view)
            break;
        // Convert BGRX -> RGB while pinned, then verify the frame was not torn.
        std::vector<unsigned char> rgbData(std::size_t{view->width} * view->height * 3);
        for (std::uint32_t y = 0; y < view->height; ++y) {
            const auto* row =
                reinterpret_cast<const unsigned char*>(view->pixels.data()) + std::size_t{y} * view->stride;
            unsigned char* dst = rgbData.data() + std::size_t{y} * view->width * 3;
            for (std::uint32_t x = 0; x < view->width; ++x) {
                dst[x * 3 + 0] = row[x * 4 + 2];
                dst[x * 3 + 1] = row[x * 4 + 1];
                dst[x * 3 + 2] = row[x * 4 + 0];
            }
        }
        const std::uint32_t w = view->width, h = view->height;
        const auto seq = view->sequence;
        const auto ts = view->timestampNs;
        if (!ring->release()) {
            view.reset();  // torn: retry
            continue;
        }
        FILE* f = out.empty() || out == "-" ? stdout : std::fopen(out.c_str(), "wb");
        if (!f) {
            std::fprintf(stderr, "remotewm-frame-pattern: cannot open %s\n", out.c_str());
            return 1;
        }
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        std::fwrite(rgbData.data(), 1, rgbData.size(), f);
        if (f != stdout)
            std::fclose(f);
        std::fprintf(stderr, "remotewm-frame-pattern: frame %llu (%ux%u, t=%llu ns, published %llu, dropped %llu)\n",
                     static_cast<unsigned long long>(seq), w, h, static_cast<unsigned long long>(ts),
                     static_cast<unsigned long long>(ring->publishedFrame()),
                     static_cast<unsigned long long>(ring->droppedFrames()));
        return 0;
    }
    std::fprintf(stderr, "remotewm-frame-pattern: no intact frame available\n");
    return 2;
}

int usage() {
    std::fprintf(stderr,
                 "usage: remotewm-frame-pattern [--width W] [--height H] [--fps N] [--buffers 2|3] [--frames K] "
                 "[--name /shm-name]\n"
                 "       remotewm-frame-pattern --read /shm-name [--out frame.ppm] [--wait-ms T]\n");
    return 64;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint32_t width = 1280, height = 720, buffers = 3;
    double fps = 30;
    std::uint64_t frames = 0;
    int waitMs = 2000;
    std::string name, readName, out;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--help" || a == "-h")
            return usage();
        if (!(v = value()))
            return usage();
        if (a == "--width")
            width = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
        else if (a == "--height")
            height = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
        else if (a == "--fps")
            fps = std::strtod(v, nullptr);
        else if (a == "--buffers")
            buffers = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
        else if (a == "--frames")
            frames = std::strtoull(v, nullptr, 10);
        else if (a == "--name")
            name = v;
        else if (a == "--read")
            readName = v;
        else if (a == "--out")
            out = v;
        else if (a == "--wait-ms")
            waitMs = std::atoi(v);
        else
            return usage();
    }
    if (!readName.empty())
        return runReader(readName, out, waitMs);
    return runWriter(width, height, fps, buffers, frames, name);
}
