#include "remotewm/frame/frame_ring.h"

#include <gtest/gtest.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cstring>
#include <functional>
#include <random>
#include <thread>

using namespace remotewm::frame;
using remotewm::ErrorCode;

namespace {

std::string testName() {
    static std::atomic<unsigned> n{0};
#ifdef _WIN32
    return "/remotewm-test-" + std::to_string(::GetCurrentProcessId()) + "-" + std::to_string(n++);
#else
    return "/remotewm-test-" + std::to_string(::getpid()) + "-" + std::to_string(n++);
#endif
}

std::uint32_t valueFor(std::uint64_t seq) {
    return static_cast<std::uint32_t>(seq * 2654435761u + 12345u);
}

void fill(std::span<std::byte> px, std::uint32_t v) {
    auto* p = reinterpret_cast<std::uint32_t*>(px.data());
    std::fill(p, p + px.size() / 4, v);
}

void fillRect(std::span<std::byte> px, std::uint32_t stride, Rect r, std::uint32_t v) {
    for (std::uint32_t y = r.y; y < r.y + r.height; ++y) {
        auto* row = reinterpret_cast<std::uint32_t*>(px.data() + std::size_t{y} * stride);
        std::fill(row + r.x, row + r.x + r.width, v);
    }
}

std::uint32_t pixelAt(const FrameView& v, std::uint32_t x, std::uint32_t y) {
    std::uint32_t out;
    std::memcpy(&out, v.pixels.data() + std::size_t{y} * v.stride + std::size_t{x} * 4, 4);
    return out;
}

// Returns true when all pixels equal `v`.
bool allEqual(std::span<const std::byte> px, std::uint32_t v) {
    const auto* p = reinterpret_cast<const std::uint32_t*>(px.data());
    for (std::size_t i = 0; i < px.size() / 4; ++i)
        if (p[i] != v)
            return false;
    return true;
}

/// Raw RW mapping of an existing ring so tests can play a hostile writer.
struct RawMap {
    void* p = nullptr;
    std::size_t size = 0;
#ifdef _WIN32
    RawMap(const std::string& name, std::size_t sz) : size(sz) {
        std::wstring native = L"Local\\remotewm-ring-";
        for (char c : name.substr(1))
            native.push_back(static_cast<wchar_t>(c));
        HANDLE h = ::OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, native.c_str());
        EXPECT_NE(h, nullptr);
        p = ::MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, size);
        ::CloseHandle(h);
    }
    ~RawMap() { ::UnmapViewOfFile(p); }
#else
    RawMap(const std::string& name, std::size_t sz) : size(sz) {
        int fd = ::shm_open(name.c_str(), O_RDWR, 0);
        EXPECT_GE(fd, 0);
        p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
    }
    ~RawMap() { ::munmap(p, size); }
#endif
    layout::RingHeader* header() { return static_cast<layout::RingHeader*>(p); }
    layout::RingControl* control() {
        return reinterpret_cast<layout::RingControl*>(static_cast<std::byte*>(p) + kControlOffset);
    }
};

}  // namespace

TEST(FrameRingGeometry, RejectsBadDimensions) {
    EXPECT_FALSE(computeGeometry(0, 10, 2));
    EXPECT_FALSE(computeGeometry(10, 0, 2));
    EXPECT_EQ(computeGeometry(16385, 10, 2).error().code, ErrorCode::ResourceExhausted);
    EXPECT_EQ(computeGeometry(10, 16385, 2).error().code, ErrorCode::ResourceExhausted);
    EXPECT_FALSE(computeGeometry(0xFFFFFFFFu, 0xFFFFFFFFu, 3));
    EXPECT_FALSE(computeGeometry(0x40000001u, 4, 2));  // width*4 would wrap in 32 bits
    EXPECT_FALSE(computeGeometry(10, 10, 1));
    EXPECT_FALSE(computeGeometry(10, 10, 4));
    EXPECT_FALSE(computeGeometry(10, 10, 0xFFFFFFFFu));
    EXPECT_FALSE(computeGeometry(10, 10, 2, PixelFormat::Bgrx8888, 39));  // < width*4
    EXPECT_FALSE(computeGeometry(10, 10, 2, PixelFormat::Bgrx8888, 42));  // not multiple of 4
    EXPECT_FALSE(computeGeometry(10, 10, 2, PixelFormat::Bgrx8888, kMaxStride + 4));
    EXPECT_FALSE(computeGeometry(10, 10, 2, static_cast<PixelFormat>(99)));
    auto max = computeGeometry(16384, 16384, 3);
    ASSERT_TRUE(max);
    EXPECT_EQ(max->bufferBytes, 16384ull * 16384 * 4);
    auto g = computeGeometry(10, 10, 2, PixelFormat::Bgra8888, 64);
    ASSERT_TRUE(g);
    EXPECT_EQ(g->bufferBytes, 640u);
    EXPECT_EQ(g->totalSize, kPixelsOffset + 2 * 4096u);
}

TEST(FrameRingNames, Validation) {
    EXPECT_TRUE(isValidRingName("/remotewm-abc-1"));
    EXPECT_FALSE(isValidRingName("remotewm"));
    EXPECT_FALSE(isValidRingName("/"));
    EXPECT_FALSE(isValidRingName("/a/b"));
    EXPECT_FALSE(isValidRingName("/.."));
    EXPECT_FALSE(isValidRingName(std::string("/") + std::string(300, 'a')));
    const auto sid = remotewm::SessionId::generate();
    const auto n1 = makeRingName(sid, 1), n2 = makeRingName(sid, 2);
    EXPECT_NE(n1, n2);
    EXPECT_TRUE(isValidRingName(n1));
    EXPECT_EQ(n1.rfind("/remotewm-", 0), 0u);
    EXPECT_FALSE(FrameRingWriter::create("bad name", 4, 4));
    EXPECT_EQ(FrameRingReader::open("/remotewm-test-does-not-exist").error().code, ErrorCode::NotFound);
}

TEST(FrameRing, CreateRejectsAndCleansUp) {
    const auto name = testName();
    EXPECT_FALSE(FrameRingWriter::create(name, 0, 4));
    EXPECT_FALSE(FrameRingWriter::create(name, 20000, 4));
    EXPECT_FALSE(FrameRingWriter::create(name, 4, 4, 5));
    EXPECT_EQ(FrameRingReader::open(name).error().code, ErrorCode::NotFound);  // nothing leaked
    {
        auto w = FrameRingWriter::create(name, 8, 8, 2);
        ASSERT_TRUE(w) << w.error().message;
        EXPECT_EQ(FrameRingWriter::create(name, 8, 8, 2).error().code, ErrorCode::AlreadyExists);
        EXPECT_TRUE(FrameRingReader::open(name));
        FrameRingWriter moved = std::move(*w);
        EXPECT_TRUE(FrameRingReader::open(name));
    }
    EXPECT_EQ(FrameRingReader::open(name).error().code, ErrorCode::NotFound);  // RAII unlink
    EXPECT_TRUE(unlinkRing(name));                                             // idempotent
}

TEST(FrameRing, ReaderMappingSurvivesWriterDestruction) {
    const auto name = testName();
    auto w = FrameRingWriter::create(name, 16, 16, 3);
    ASSERT_TRUE(w);
    fill(w->beginFrame(), 0xABCDEF01u);
    ASSERT_TRUE(w->publish({}, true));
    auto r = FrameRingReader::open(name);
    ASSERT_TRUE(r);
    auto v = r->acquireLatest();
    ASSERT_TRUE(v);
    w = FrameRingWriter::create(testName(), 32, 32, 2);  // "resize": new ring, old one unlinked
    ASSERT_TRUE(w);
    EXPECT_TRUE(allEqual(v->pixels, 0xABCDEF01u));
    EXPECT_TRUE(r->release());
    EXPECT_EQ(FrameRingReader::open(name).error().code, ErrorCode::NotFound);
}

TEST(FrameRing, TextureImportRequiresRecentFeedback) {
    const auto name = testName();
    auto w = FrameRingWriter::create(name, 8, 8, 3);
    ASSERT_TRUE(w);
    auto r = FrameRingReader::open(name);
    ASSERT_TRUE(r);
    EXPECT_FALSE(w->gpuReady());
    PublishInfo info;
    info.texture.nonce[0] = 0xab;
    info.texture.key = 1;
    fill(w->beginFrame(), 42);
    ASSERT_TRUE(w->publish({}, true, info));
    auto frame = r->acquireLatest();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->texture.name(), L"Local\\RemoteWM-video-ab000000000000000000000000000000");
    EXPECT_EQ(frame->texture.key, frame->sequence);
    EXPECT_TRUE(allEqual(frame->pixels, 42));
    r->acknowledgeTexture(1000);
    EXPECT_FALSE(w->gpuReady());
    r->acknowledgeTexture(frame->sequence);
    EXPECT_TRUE(w->gpuReady());
    for (int i = 0; i < 3; ++i) {
        fill(w->beginFrame(), 43);
        ASSERT_TRUE(w->publish({}, true));
    }
    EXPECT_FALSE(w->gpuReady());
    frame = r->acquireLatest();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->texture.key, 0u);
    r->acknowledgeTexture(frame->sequence);
    r->acknowledgeTexture(0);
    EXPECT_FALSE(w->gpuReady());
}

TEST(FrameRing, PublishWithoutBeginFails) {
    auto w = FrameRingWriter::create(testName(), 8, 8, 2);
    ASSERT_TRUE(w);
    EXPECT_FALSE(w->publish({}, true));
    auto a = w->beginFrame();
    auto b = w->beginFrame();
    EXPECT_EQ(a.data(), b.data());
    EXPECT_EQ(a.size(), 8u * 8 * 4);
    EXPECT_TRUE(w->publish({}, true));
    EXPECT_FALSE(w->publish({}, true));
}

TEST(FrameRing, LatestWinsAndDropCounter) {
    for (std::uint32_t buffers : {2u, 3u}) {
        const auto name = testName();
        auto w = FrameRingWriter::create(name, 32, 16, buffers);
        ASSERT_TRUE(w);
        auto r = FrameRingReader::open(name);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_FALSE(r->acquireLatest());
        EXPECT_FALSE(r->acquireLatest(AcquireMode::AllowRepeat));

        for (std::uint64_t s = 1; s <= 5; ++s) {
            fill(w->beginFrame(BeginMode::Discard), valueFor(s));
            PublishInfo info;
            info.timestampNs = 1000 + s;
            info.cursorSequence = 77 + s;
            ASSERT_TRUE(w->publish({}, false, info));
        }
        EXPECT_EQ(w->publishedFrame(), 5u);
        EXPECT_EQ(w->droppedFrames(), 4u);
        EXPECT_EQ(r->droppedFrames(), 4u);
        EXPECT_EQ(r->publishedFrame(), 5u);

        auto v = r->acquireLatest();
        ASSERT_TRUE(v);
        EXPECT_EQ(v->sequence, 5u);
        EXPECT_EQ(v->timestampNs, 1005u);
        EXPECT_EQ(v->cursorSequence, 82u);
        EXPECT_TRUE(v->full);
        EXPECT_EQ(v->width, 32u);
        EXPECT_EQ(v->height, 16u);
        EXPECT_EQ(v->stride, 128u);
        EXPECT_TRUE(allEqual(v->pixels, valueFor(5)));
        EXPECT_FALSE(r->acquireLatest());  // nothing new; still holding 5
        EXPECT_TRUE(r->holdsFrame());
        auto again = r->acquireLatest(AcquireMode::AllowRepeat);
        ASSERT_TRUE(again);
        EXPECT_EQ(again->sequence, 5u);
        EXPECT_TRUE(again->full);
        EXPECT_TRUE(r->release());
        EXPECT_FALSE(r->release());
        EXPECT_EQ(w->acknowledgedFrame(), 5u);
        EXPECT_EQ(w->droppedFrames(), 4u);
    }
}

TEST(FrameRing, WriterNeverTouchesPinnedSlot) {
    for (std::uint32_t buffers : {2u, 3u}) {
        const auto name = testName();
        auto w = FrameRingWriter::create(name, 16, 16, buffers);
        ASSERT_TRUE(w);
        auto r = FrameRingReader::open(name);
        ASSERT_TRUE(r);
        fill(w->beginFrame(BeginMode::Discard), valueFor(1));
        ASSERT_TRUE(w->publish({}, true));
        auto held = r->acquireLatest();
        ASSERT_TRUE(held);
        for (std::uint64_t s = 2; s <= 20; ++s) {
            auto px = w->beginFrame(BeginMode::Discard);
            EXPECT_NE(static_cast<const void*>(px.data()), static_cast<const void*>(held->pixels.data()));
            fill(px, valueFor(s));
            ASSERT_TRUE(w->publish({}, true));
            EXPECT_TRUE(r->stillValid());
        }
        EXPECT_TRUE(allEqual(held->pixels, valueFor(1)));
        EXPECT_EQ(w->droppedFrames(), 18u);  // frames 2..19 overwritten unconsumed
        auto next = r->acquireLatest();
        ASSERT_TRUE(next);
        EXPECT_EQ(next->sequence, 20u);
        EXPECT_TRUE(allEqual(next->pixels, valueFor(20)));
        EXPECT_EQ(r->tornFrames(), 0u);
    }
}

TEST(FrameRing, PreserveLatestAndAccumulatedDamage) {
    for (std::uint32_t buffers : {2u, 3u}) {
        const auto name = testName();
        auto w = FrameRingWriter::create(name, 64, 64, buffers);
        ASSERT_TRUE(w);
        auto r = FrameRingReader::open(name);
        ASSERT_TRUE(r);
        const std::uint32_t stride = w->stride();

        fill(w->beginFrame(), 0x11111111u);
        ASSERT_TRUE(w->publish({}, true));
        auto v1 = r->acquireLatest();
        ASSERT_TRUE(v1);
        EXPECT_TRUE(v1->full);
        EXPECT_TRUE(r->release());

        const Rect a{2, 2, 4, 4}, b{40, 40, 8, 8}, c{20, 5, 3, 3};
        fillRect(w->beginFrame(), stride, a, 0x22222222u);
        ASSERT_TRUE(w->publish(std::span<const Rect>(&a, 1)));
        fillRect(w->beginFrame(), stride, b, 0x33333333u);
        ASSERT_TRUE(w->publish(std::span<const Rect>(&b, 1)));

        auto v3 = r->acquireLatest();  // skipped frame 2: damage must cover a and b
        ASSERT_TRUE(v3);
        EXPECT_EQ(v3->sequence, 3u);
        EXPECT_FALSE(v3->full);
        ASSERT_EQ(v3->dirtyRects.size(), 2u);
        EXPECT_TRUE((v3->dirtyRects[0] == a && v3->dirtyRects[1] == b) ||
                    (v3->dirtyRects[0] == b && v3->dirtyRects[1] == a));
        EXPECT_EQ(pixelAt(*v3, 0, 0), 0x11111111u);
        EXPECT_EQ(pixelAt(*v3, 3, 3), 0x22222222u);  // preserved from skipped frame 2
        EXPECT_EQ(pixelAt(*v3, 41, 41), 0x33333333u);
        EXPECT_EQ(pixelAt(*v3, 63, 63), 0x11111111u);
        EXPECT_TRUE(r->release());

        fillRect(w->beginFrame(), stride, c, 0x44444444u);
        ASSERT_TRUE(w->publish(std::span<const Rect>(&c, 1)));
        auto v4 = r->acquireLatest();
        ASSERT_TRUE(v4);
        EXPECT_FALSE(v4->full);
        ASSERT_EQ(v4->dirtyRects.size(), 1u);
        EXPECT_EQ(v4->dirtyRects[0], c);
        EXPECT_EQ(pixelAt(*v4, 3, 3), 0x22222222u);
        EXPECT_EQ(pixelAt(*v4, 21, 6), 0x44444444u);

        r->invalidateDamageHistory();
        (void)w->beginFrame();
        ASSERT_TRUE(w->publish({}));  // empty damage
        auto v5 = r->acquireLatest();
        ASSERT_TRUE(v5);
        EXPECT_TRUE(v5->full);  // history invalidated
        (void)w->beginFrame();
        ASSERT_TRUE(w->publish({}));
        auto v6 = r->acquireLatest();
        ASSERT_TRUE(v6);
        EXPECT_FALSE(v6->full);
        EXPECT_TRUE(v6->dirtyRects.empty());
        EXPECT_EQ(pixelAt(*v6, 41, 41), 0x33333333u);
    }
}

TEST(FrameRing, DirtyRectOverflowBecomesFull) {
    const auto name = testName();
    auto w = FrameRingWriter::create(name, 1024, 1024, 3);
    ASSERT_TRUE(w);
    auto r = FrameRingReader::open(name);
    ASSERT_TRUE(r);
    (void)w->beginFrame();
    ASSERT_TRUE(w->publish({}, true));
    ASSERT_TRUE(r->acquireLatest());
    // Reader never acks again; writer publishes many frames with scattered rects.
    std::vector<Rect> rects;
    for (std::uint32_t i = 0; i < 200; ++i)
        rects.push_back({(i * 37) % 1000, (i * 91) % 1000, 3, 3});
    (void)w->beginFrame();
    ASSERT_TRUE(w->publish(rects));
    auto v = r->acquireLatest();
    ASSERT_TRUE(v);
    EXPECT_FALSE(v->full);
    EXPECT_LE(v->dirtyRects.size(), kMaxDirtyRects);
    for (int i = 0; i < 20; ++i) {  // history cap exceeded without the reader acquiring => full
        (void)w->beginFrame();
        const Rect one{static_cast<std::uint32_t>(i), 0, 1, 1};
        ASSERT_TRUE(w->publish(std::span<const Rect>(&one, 1)));
    }
    auto v2 = r->acquireLatest();
    ASSERT_TRUE(v2);
    EXPECT_TRUE(v2->full);
}

// ── hostile writer ──────────────────────────────────────────────────────────────────────────────

TEST(FrameRingHostile, HeaderTable) {
    struct Case {
        const char* what;
        std::function<void(layout::RingHeader&)> mutate;
    };
    const Case cases[] = {
        {"magic", [](auto& h) { h.magic ^= 1; }},
        {"version", [](auto& h) { h.version = 2; }},
        {"version0", [](auto& h) { h.version = 0; }},
        {"format0", [](auto& h) { h.pixelFormat = 0; }},
        {"format99", [](auto& h) { h.pixelFormat = 99; }},
        {"width0", [](auto& h) { h.width = 0; }},
        {"widthHuge", [](auto& h) { h.width = 0xFFFFFFFFu; }},
        {"widthOverMax",
         [](auto& h) {
             h.width = 16385;
             h.stride = 16385 * 4;
         }},
        {"widthGtStride", [](auto& h) { h.width = 64; }},
        {"height0", [](auto& h) { h.height = 0; }},
        {"heightHuge", [](auto& h) { h.height = 0xFFFFFFFFu; }},
        {"heightBigger", [](auto& h) { h.height = 4096; }},
        {"heightPlus", [](auto& h) { h.height = 16384; }},
        {"stride0", [](auto& h) { h.stride = 0; }},
        {"strideSmall", [](auto& h) { h.stride = 60; }},
        {"strideOdd", [](auto& h) { h.stride = 66; }},
        {"strideHuge", [](auto& h) { h.stride = 0xFFFFFFFCu; }},
        {"strideBigger", [](auto& h) { h.stride = 65536; }},
        {"buffers0", [](auto& h) { h.bufferCount = 0; }},
        {"buffers1", [](auto& h) { h.bufferCount = 1; }},
        {"buffers3", [](auto& h) { h.bufferCount = 3; }},  // object only holds 2
        {"buffers4", [](auto& h) { h.bufferCount = 4; }},
        {"buffersHuge", [](auto& h) { h.bufferCount = 0xFFFFFFFFu; }},
        {"controlOffset", [](auto& h) { h.controlOffset = 0; }},
        {"pixelsOffset", [](auto& h) { h.pixelsOffset = 4096; }},
        {"pixelsOffsetHuge", [](auto& h) { h.pixelsOffset = 0xFFFF0000u; }},
        {"slotSpacing0", [](auto& h) { h.slotSpacing = 0; }},
        {"slotSpacingHuge", [](auto& h) { h.slotSpacing = ~0ull; }},
        {"totalSize0", [](auto& h) { h.totalSize = 0; }},
        {"totalSizeHuge", [](auto& h) { h.totalSize = ~0ull; }},
    };
    for (const Case& c : cases) {
        const auto name = testName();
        auto w = FrameRingWriter::create(name, 16, 16, 2);
        ASSERT_TRUE(w);
        ASSERT_TRUE(FrameRingReader::open(name)) << "baseline";
        {
            RawMap raw(name, static_cast<std::size_t>(w->geometry().totalSize));
            c.mutate(*raw.header());
        }
        auto r = FrameRingReader::open(name);
        ASSERT_FALSE(r) << c.what;
        EXPECT_EQ(r.error().code, ErrorCode::ProtocolError) << c.what;
    }
}

#ifndef _WIN32  // shm objects can be resized; sections cannot (FrameRingSection.* covers Windows)
TEST(FrameRingHostile, ObjectSizeMismatch) {
    // Too small to hold even the fixed regions.
    for (off_t size : {off_t{0}, off_t{10}, off_t{4096}, off_t{kPixelsOffset - 1}}) {
        const auto name = testName();
        int fd = ::shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        ASSERT_GE(fd, 0);
        ASSERT_EQ(::ftruncate(fd, size), 0);
        ::close(fd);
        auto r = FrameRingReader::open(name);
        EXPECT_FALSE(r);
        ::shm_unlink(name.c_str());
    }
    // Valid header, then the object is truncated below the declared geometry.
    const auto name = testName();
    auto w = FrameRingWriter::create(name, 64, 64, 3);
    ASSERT_TRUE(w);
    int fd = ::shm_open(name.c_str(), O_RDWR, 0);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(::ftruncate(fd, static_cast<off_t>(w->geometry().totalSize - 4096)), 0);
    ::close(fd);
    auto r = FrameRingReader::open(name);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::ProtocolError);
    // All-zero object of plausible size.
    const auto zname = testName();
    fd = ::shm_open(zname.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(::ftruncate(fd, 1 << 20), 0);
    ::close(fd);
    EXPECT_FALSE(FrameRingReader::open(zname));
    ::shm_unlink(zname.c_str());
}
#endif

TEST(FrameRingHostile, PerFrameMetadataAndState) {
    const auto name = testName();
    auto w = FrameRingWriter::create(name, 32, 32, 3);
    ASSERT_TRUE(w);
    auto r = FrameRingReader::open(name);
    ASSERT_TRUE(r);
    RawMap raw(name, static_cast<std::size_t>(w->geometry().totalSize));

    auto publishSmall = [&] {
        (void)w->beginFrame();
        const Rect one{1, 1, 2, 2};
        ASSERT_TRUE(w->publish(std::span<const Rect>(&one, 1)));
    };
    auto latestSlot = [&] { return raw.control()->state.load() & layout::kLatestMask; };

    publishSmall();
    ASSERT_TRUE(r->acquireLatest());
    EXPECT_TRUE(r->release());

    // Hostile rect count.
    publishSmall();
    raw.header()->slotMeta[latestSlot()].rectCount = 0xFFFFFFFFu;
    auto v = r->acquireLatest();
    ASSERT_TRUE(v);
    EXPECT_TRUE(v->full);
    EXPECT_TRUE(v->dirtyRects.empty());
    EXPECT_TRUE(r->release());

    // Out-of-bounds rects are clamped / dropped.
    publishSmall();
    {
        auto& m = raw.header()->slotMeta[latestSlot()];
        m.rectCount = 3;
        m.rects[0] = Rect{30, 30, 0xFFFFFFFFu, 0xFFFFFFFFu};
        m.rects[1] = Rect{0xFFFFFFFFu, 0xFFFFFFFFu, 5, 5};
        m.rects[2] = Rect{5000, 1, 1, 1};
    }
    v = r->acquireLatest();
    ASSERT_TRUE(v);
    EXPECT_FALSE(v->full);
    ASSERT_EQ(v->dirtyRects.size(), 1u);
    EXPECT_EQ(v->dirtyRects[0], (Rect{30, 30, 2, 2}));
    EXPECT_TRUE(r->release());

    // Bogus damage base (in the future) => full.
    publishSmall();
    raw.header()->slotMeta[latestSlot()].damageBaseSequence = ~0ull;
    v = r->acquireLatest();
    ASSERT_TRUE(v);
    EXPECT_TRUE(v->full);
    EXPECT_TRUE(r->release());

    // Writer scribbles on a pinned slot (generation changes) => release reports torn.
    publishSmall();
    v = r->acquireLatest();
    ASSERT_TRUE(v);
    EXPECT_TRUE(r->stillValid());
    raw.header()->slotMeta[latestSlot()].generation.fetch_add(1);
    EXPECT_FALSE(r->stillValid());
    EXPECT_FALSE(r->release());
    EXPECT_EQ(r->tornFrames(), 1u);
    raw.header()->slotMeta[latestSlot()].generation.fetch_add(1);  // restore even

    // Published slot whose generation is odd ("still being written") is rejected.
    publishSmall();
    raw.header()->slotMeta[latestSlot()].generation.fetch_add(1);
    EXPECT_FALSE(r->acquireLatest());
    EXPECT_FALSE(r->holdsFrame());
    EXPECT_EQ(r->tornFrames(), 2u);
    raw.header()->slotMeta[latestSlot()].generation.fetch_add(1);

    // Garbage slot index in the state word.
    const auto saved = raw.control()->state.load();
    raw.control()->state.store((saved & ~layout::kLatestMask) | 7u | layout::kFreshBit);
    EXPECT_FALSE(r->acquireLatest());
    EXPECT_FALSE(r->acquireLatest(AcquireMode::AllowRepeat));
    raw.control()->state.store(saved);

    // Hostile reader side: garbage pin / ack must not break the writer.
    raw.control()->state.store((saved & ~layout::kPinnedMask) | (0x42ull << layout::kPinnedShift));
    raw.control()->acknowledgedFrame.store(~0ull);
    publishSmall();
    EXPECT_LE(w->acknowledgedFrame(), w->publishedFrame());
}

// ── concurrency ─────────────────────────────────────────────────────────────────────────────────

namespace {

struct StressResult {
    std::uint64_t framesRead = 0;
    std::uint64_t errors = 0;
};

// Every frame is filled with a single value derived from its sequence; the last pixel carries a checksum.
StressResult solidStress(std::uint32_t buffers, std::uint64_t frames, bool slowReader, bool memfd = false) {
    const auto name = testName();
    auto w = memfd ? FrameRingWriter::createMemfd(96, 64, buffers) : FrameRingWriter::create(name, 96, 64, buffers);
    EXPECT_TRUE(w);
    auto r = memfd ? FrameRingReader::openFd(w->dupFd().value_or(-1)) : FrameRingReader::open(name);
    EXPECT_TRUE(r);
    StressResult res;
    std::atomic<bool> done{false};

    std::thread reader([&] {
        std::uint64_t last = 0;
        auto check = [&](const FrameView& v) {
            const auto* p = reinterpret_cast<const std::uint32_t*>(v.pixels.data());
            const std::size_t n = v.pixels.size() / 4;
            const std::uint32_t expect = valueFor(v.sequence);
            std::uint32_t sum = 0;
            for (std::size_t i = 0; i + 1 < n; ++i) {
                if (p[i] != expect) {
                    ++res.errors;
                    return;
                }
                sum += p[i];
            }
            if (p[n - 1] != ~sum)
                ++res.errors;
        };
        for (;;) {
            const bool finishing = done.load(std::memory_order_acquire);
            auto v = r->acquireLatest();
            if (v) {
                if (v->sequence <= last)
                    ++res.errors;
                last = v->sequence;
                check(*v);
                if (slowReader)
                    std::this_thread::yield();
                check(*v);  // still intact after the writer had time to run
                if (!r->release())
                    ++res.errors;
                ++res.framesRead;
            } else if (finishing) {
                break;
            }
        }
        if (last != frames)
            ++res.errors;  // the final frame must always be delivered
    });

    for (std::uint64_t s = 1; s <= frames; ++s) {
        auto px = w->beginFrame(BeginMode::Discard);
        auto* p = reinterpret_cast<std::uint32_t*>(px.data());
        const std::size_t n = px.size() / 4;
        const std::uint32_t val = valueFor(s);
        std::uint32_t sum = 0;
        for (std::size_t i = 0; i + 1 < n; ++i) {
            p[i] = val;
            sum += val;
        }
        p[n - 1] = ~sum;
        EXPECT_TRUE(w->publish({}, true));
    }
    done.store(true, std::memory_order_release);
    reader.join();
    EXPECT_EQ(r->tornFrames(), 0u);
    EXPECT_EQ(w->publishedFrame(), frames);
    EXPECT_LE(res.framesRead + w->droppedFrames(), frames);
    return res;
}

}  // namespace

TEST(FrameRingStress, NoTornFramesTwoBuffers) {
    for (bool slow : {false, true}) {
        const auto res = solidStress(2, 20000, slow);
        EXPECT_EQ(res.errors, 0u);
        EXPECT_GT(res.framesRead, 0u);
    }
}

TEST(FrameRingStress, NoTornFramesThreeBuffers) {
    for (bool slow : {false, true}) {
        const auto res = solidStress(3, 20000, slow);
        EXPECT_EQ(res.errors, 0u);
        EXPECT_GT(res.framesRead, 0u);
    }
}

// Partial updates: the reader keeps a shadow copy and applies only the reported damage; the shadow must
// always equal the frame (validates PreserveLatest + accumulated damage under frame skipping).
TEST(FrameRingStress, PartialDamageShadowMatches) {
    for (std::uint32_t buffers : {2u, 3u}) {
        const auto name = testName();
        const std::uint32_t W = 80, H = 60;
        auto w = FrameRingWriter::create(name, W, H, buffers);
        ASSERT_TRUE(w);
        auto r = FrameRingReader::open(name);
        ASSERT_TRUE(r);
        std::atomic<bool> done{false};
        std::atomic<std::uint64_t> errors{0}, partial{0}, reads{0};

        std::thread reader([&] {
            std::vector<std::byte> shadow(std::size_t{W} * H * 4);
            for (;;) {
                const bool finishing = done.load(std::memory_order_acquire);
                auto v = r->acquireLatest();
                if (!v) {
                    if (finishing)
                        break;
                    continue;
                }
                if (v->full) {
                    std::memcpy(shadow.data(), v->pixels.data(), shadow.size());
                } else {
                    ++partial;
                    for (const Rect& d : v->dirtyRects)
                        for (std::uint32_t y = d.y; y < d.y + d.height; ++y)
                            std::memcpy(shadow.data() + (std::size_t{y} * W + d.x) * 4,
                                        v->pixels.data() + std::size_t{y} * v->stride + std::size_t{d.x} * 4,
                                        std::size_t{d.width} * 4);
                }
                if (std::memcmp(shadow.data(), v->pixels.data(), shadow.size()) != 0)
                    ++errors;
                if (!r->release())
                    ++errors;
                ++reads;
            }
        });

        std::mt19937 gen(1234 + buffers);
        auto rng = [&gen] { return static_cast<std::uint32_t>(gen()); };
        std::vector<std::uint32_t> model(std::size_t{W} * H, 0);
        const std::uint64_t frames = 20000;
        for (std::uint64_t s = 1; s <= frames; ++s) {
            auto px = w->beginFrame();
            Rect rects[2];
            for (Rect& d : rects) {
                d.x = rng() % W;
                d.y = rng() % H;
                d.width = 1 + rng() % (W - d.x);
                d.height = 1 + rng() % (H - d.y);
                if (rng() % 4) {  // mostly small
                    d.width = std::min(d.width, 6u);
                    d.height = std::min(d.height, 6u);
                }
                fillRect(px, w->stride(), d, static_cast<std::uint32_t>(s));
                for (std::uint32_t y = d.y; y < d.y + d.height; ++y)
                    std::fill_n(model.begin() + std::size_t{y} * W + d.x, d.width, static_cast<std::uint32_t>(s));
            }
            // The slot handed out must already equal the model (PreserveLatest correctness).
            if (s % 97 == 0 && std::memcmp(px.data(), model.data(), px.size()) != 0)
                ++errors;
            ASSERT_TRUE(w->publish(rects));
            if (s % 8 == 0)
                std::this_thread::yield();
        }
        done.store(true, std::memory_order_release);
        reader.join();
        EXPECT_EQ(errors.load(), 0u);
        EXPECT_GT(reads.load(), 0u);
        EXPECT_EQ(r->tornFrames(), 0u);
    }
}

#ifdef _WIN32
// ───────────────────────── Windows sections (ADR 0016): the memfd contract's analogue ─────────────────────────

namespace {
// A pagefile section of `size` bytes with a byte-exact copy of the valid ring `w` (or zeros), created with `flags`.
int sectionCopy(const FrameRingWriter* w, std::uint64_t size, DWORD flags = SEC_COMMIT) {
    HANDLE h = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | flags,
                                    static_cast<DWORD>(size >> 32), static_cast<DWORD>(size & 0xffffffffu), nullptr);
    EXPECT_NE(h, nullptr);
    if (w && h) {
        void* dst = ::MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(size));
        const auto copy = std::min<std::uint64_t>(size, w->geometry().totalSize);
        void* src = ::MapViewOfFile(LongToHandle(w->fd()), FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(copy));
        if (flags & SEC_RESERVE)
            ::VirtualAlloc(dst, static_cast<SIZE_T>(size), MEM_COMMIT, PAGE_READWRITE);
        EXPECT_TRUE(dst && src);
        if (dst && src)
            std::memcpy(dst, src, static_cast<std::size_t>(copy));
        ::UnmapViewOfFile(src);
        ::UnmapViewOfFile(dst);
    }
    return HandleToLong(h);
}
}  // namespace

TEST(FrameRingSection, CreateRoundTripsAndRelayCheck) {
    auto w = FrameRingWriter::createMemfd(320, 200, 3);
    ASSERT_TRUE(w) << w.error().message;
    EXPECT_TRUE(w->isMemfd());
    EXPECT_TRUE(checkRingFd(w->fd(), w->geometry().totalSize));
    EXPECT_EQ(checkRingFd(w->fd(), w->geometry().totalSize + 4096).error().code, ErrorCode::ProtocolError);
    auto dup = w->dupFd();
    ASSERT_TRUE(dup);
    auto r = FrameRingReader::openFd(*dup);  // consumes the duplicate
    ASSERT_TRUE(r) << r.error().message;
    DWORD flags = 0;
    EXPECT_FALSE(::GetHandleInformation(LongToHandle(*dup), &flags)) << "openFd must close the handle it was given";
    auto px = w->beginFrame(BeginMode::Discard);
    fill(px, 0x11223344u);
    ASSERT_TRUE(w->publish({}, true));
    auto v = r->acquireLatest();
    ASSERT_TRUE(v);
    EXPECT_EQ(pixelAt(*v, 5, 7), 0x11223344u);
    EXPECT_TRUE(r->release());
    // The reader's mapping outlives the writer (like a memfd after the worker exits).
    w = std::unexpected(remotewm::Error{ErrorCode::Unknown, "gone"});
    EXPECT_EQ(r->geometry().width, 320u);
}

TEST(FrameRingSection, ReaderRejectsReserveWrongSizeAndNonSections) {
    auto w = FrameRingWriter::createMemfd(64, 64, 2);
    ASSERT_TRUE(w);
    const auto n = w->geometry().totalSize;
    // An exact committed copy is accepted.
    {
        auto r = FrameRingReader::openFd(sectionCopy(&*w, n));
        EXPECT_TRUE(r) << r.error().message;
    }
    // SEC_RESERVE: pages may be uncommitted (the reader would fault): refused.
    EXPECT_EQ(FrameRingReader::openFd(sectionCopy(&*w, n, SEC_RESERVE)).error().code, ErrorCode::ProtocolError);
    // Larger than the header says.
    EXPECT_EQ(FrameRingReader::openFd(sectionCopy(&*w, n + 65536)).error().code, ErrorCode::ProtocolError);
    // Too small for the fixed regions; all zeros.
    EXPECT_FALSE(FrameRingReader::openFd(sectionCopy(nullptr, 4096)));
    EXPECT_FALSE(FrameRingReader::openFd(sectionCopy(nullptr, 1 << 20)));
    // Not a section at all: a pipe.
    HANDLE pr = nullptr, pw = nullptr;
    ASSERT_TRUE(::CreatePipe(&pr, &pw, nullptr, 0));
    ::CloseHandle(pw);
    EXPECT_EQ(FrameRingReader::openFd(HandleToLong(pr)).error().code, ErrorCode::ProtocolError);
    EXPECT_EQ(checkRingFd(-1).error().code, ErrorCode::InvalidArgument);
}

TEST(FrameRingSection, RelayedHandleCarriesOnlyReaderRights) {
    auto w = FrameRingWriter::createMemfd(64, 64, 2);
    ASSERT_TRUE(w);
    auto dup = w->dupFd();
    ASSERT_TRUE(dup);
    const int relayed = readerRingFd(*dup);  // consumes *dup
    ASSERT_NE(relayed, -1);
    EXPECT_TRUE(checkRingFd(relayed, w->geometry().totalSize));  // SECTION_QUERY kept
    auto r = FrameRingReader::openFd(relayed);                   // map read / write kept
    EXPECT_TRUE(r) << r.error().message;
}

TEST(FrameRingSection, StressNoTornFrames) {
    auto res = solidStress(3, 3000, true, true);
    EXPECT_EQ(res.errors, 0u);
    EXPECT_GT(res.framesRead, 0u);
}
#else
// ───────────────────────────── sealed memfd mode (security review finding 4) ─────────────────────────────

namespace {

int openFdCount() {
    int n = 0;
    for (int fd = 0; fd < 1024; ++fd)
        if (::fcntl(fd, F_GETFD) != -1)
            ++n;
    return n;
}

bool sendOneFd(int sock, int fd) {
    char byte = 'F';
    iovec iov{&byte, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(c), &fd, sizeof(int));
    return ::sendmsg(sock, &msg, MSG_NOSIGNAL) == 1;
}

int recvOneFd(int sock) {
    char byte = 0;
    iovec iov{&byte, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    if (::recvmsg(sock, &msg, MSG_CMSG_CLOEXEC) != 1)
        return -1;
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
        return -1;
    int fd = -1;
    std::memcpy(&fd, CMSG_DATA(c), sizeof(int));
    return fd;
}

}  // namespace

TEST(FrameRingMemfd, CreateSealsAndRoundTrips) {
    const int before = openFdCount();
    {
        auto w = FrameRingWriter::createMemfd(64, 32, 3);
        ASSERT_TRUE(w) << w.error().message;
        EXPECT_TRUE(w->isMemfd());
        EXPECT_TRUE(w->name().empty());
        ASSERT_GE(w->fd(), 0);
        EXPECT_NE(::fcntl(w->fd(), F_GETFD) & FD_CLOEXEC, 0);

        const int seals = ::fcntl(w->fd(), F_GET_SEALS);
        ASSERT_GE(seals, 0);
        EXPECT_EQ(seals & (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL), F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
        EXPECT_EQ(static_cast<unsigned>(F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL), requiredRingSeals());
        EXPECT_EQ(seals & F_SEAL_WRITE, 0);  // the writer still needs writable mappings

        struct stat st{};
        ASSERT_EQ(::fstat(w->fd(), &st), 0);
        EXPECT_EQ(static_cast<std::uint64_t>(st.st_size), w->geometry().totalSize);

        // Not even the creator can resize the object or change the seals after creation.
        errno = 0;
        EXPECT_EQ(::ftruncate(w->fd(), static_cast<off_t>(kPixelsOffset)), -1);
        EXPECT_EQ(errno, EPERM);
        errno = 0;
        EXPECT_EQ(::ftruncate(w->fd(), 0), -1);
        EXPECT_EQ(errno, EPERM);
        errno = 0;
        EXPECT_EQ(::ftruncate(w->fd(), st.st_size + 4096), -1);
        EXPECT_EQ(errno, EPERM);
        errno = 0;
        EXPECT_EQ(::fcntl(w->fd(), F_ADD_SEALS, F_SEAL_WRITE), -1);
        EXPECT_EQ(errno, EPERM);
        ASSERT_EQ(::fstat(w->fd(), &st), 0);
        EXPECT_EQ(static_cast<std::uint64_t>(st.st_size), w->geometry().totalSize);

        auto dup = w->dupFd();
        ASSERT_TRUE(dup);
        auto r = FrameRingReader::openFd(*dup);  // consumes the dup
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(::fcntl(*dup, F_GETFD), -1) << "openFd must close the fd it was given";
        EXPECT_EQ(r->geometry().width, 64u);
        EXPECT_EQ(r->geometry().height, 32u);
        EXPECT_EQ(r->geometry().bufferCount, 3u);
        EXPECT_FALSE(r->acquireLatest());

        fill(w->beginFrame(BeginMode::Discard), 0xAABBCCDD);
        ASSERT_TRUE(w->publish({}, true));
        auto v = r->acquireLatest();
        ASSERT_TRUE(v);
        EXPECT_TRUE(allEqual(v->pixels, 0xAABBCCDD));
        EXPECT_TRUE(r->release());
        EXPECT_EQ(w->acknowledgedFrame(), 1u);

        // Moving the writer keeps the fd; the moved-from object no longer owns it.
        FrameRingWriter moved = std::move(*w);
        EXPECT_GE(moved.fd(), 0);
        EXPECT_EQ(w->fd(), -1);
        fill(moved.beginFrame(BeginMode::Discard), 0x11223344);
        ASSERT_TRUE(moved.publish({}, true));
        v = r->acquireLatest();
        ASSERT_TRUE(v);
        EXPECT_TRUE(allEqual(v->pixels, 0x11223344));

        // A named ring has no fd to hand out.
        const auto name = testName();
        auto named = FrameRingWriter::create(name, 8, 8);
        ASSERT_TRUE(named);
        EXPECT_EQ(named->fd(), -1);
        EXPECT_FALSE(named->isMemfd());
        EXPECT_EQ(named->dupFd().error().code, ErrorCode::Unsupported);
    }
    EXPECT_EQ(openFdCount(), before) << "fd leak";
}

TEST(FrameRingMemfd, ReaderRejectsUnsealedWrongKindAndWrongSize) {
    const int before = openFdCount();
    const auto geo = computeGeometry(16, 16, 2);
    ASSERT_TRUE(geo);

    // Builds a memfd holding a byte-exact copy of a valid ring of `size` bytes, sealed with `seals`.
    auto makeCopy = [&](unsigned flags, std::uint64_t size, int seals) {
        auto w = FrameRingWriter::createMemfd(16, 16, 2);
        EXPECT_TRUE(w);
        const int fd = ::memfd_create("remotewm-test", flags);
        EXPECT_GE(fd, 0);
        EXPECT_EQ(::ftruncate(fd, static_cast<off_t>(size)), 0);
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(size, geo->totalSize));
        void* src = ::mmap(nullptr, n, PROT_READ, MAP_SHARED, w->fd(), 0);
        void* dst = ::mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        EXPECT_NE(src, MAP_FAILED);
        EXPECT_NE(dst, MAP_FAILED);
        std::memcpy(dst, src, n);
        ::munmap(src, n);
        ::munmap(dst, n);
        if (seals) {
            EXPECT_EQ(::fcntl(fd, F_ADD_SEALS, seals), 0);
        }
        return fd;
    };
    const int all = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;

    // Control: a correctly sealed exact copy is accepted, so the rejections below are about seals/size.
    {
        auto r = FrameRingReader::openFd(makeCopy(MFD_CLOEXEC | MFD_ALLOW_SEALING, geo->totalSize, all));
        EXPECT_TRUE(r) << r.error().message;
    }
    // Sealable but not sealed at all: the sender could still truncate it.
    EXPECT_EQ(FrameRingReader::openFd(makeCopy(MFD_CLOEXEC | MFD_ALLOW_SEALING, geo->totalSize, 0)).error().code,
              ErrorCode::ProtocolError);
    // Each required seal missing in turn.
    for (int missing : {F_SEAL_SHRINK, F_SEAL_GROW, F_SEAL_SEAL}) {
        auto r = FrameRingReader::openFd(makeCopy(MFD_CLOEXEC | MFD_ALLOW_SEALING, geo->totalSize, all & ~missing));
        ASSERT_FALSE(r) << "missing seal " << missing;
        EXPECT_EQ(r.error().code, ErrorCode::ProtocolError);
    }
    // memfd created without MFD_ALLOW_SEALING (carries F_SEAL_SEAL only).
    EXPECT_EQ(FrameRingReader::openFd(makeCopy(MFD_CLOEXEC, geo->totalSize, 0)).error().code, ErrorCode::ProtocolError);
    // Wrong size: larger than the header says, smaller than the header says, smaller than the fixed regions.
    EXPECT_EQ(
        FrameRingReader::openFd(makeCopy(MFD_CLOEXEC | MFD_ALLOW_SEALING, geo->totalSize + 4096, all)).error().code,
        ErrorCode::ProtocolError);
    EXPECT_EQ(
        FrameRingReader::openFd(makeCopy(MFD_CLOEXEC | MFD_ALLOW_SEALING, geo->totalSize - 4096, all)).error().code,
        ErrorCode::ProtocolError);
    EXPECT_EQ(FrameRingReader::openFd(makeCopy(MFD_CLOEXEC | MFD_ALLOW_SEALING, 4096, all)).error().code,
              ErrorCode::ProtocolError);
    // Sealed, right size, garbage header.
    {
        const int fd = ::memfd_create("remotewm-test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        ASSERT_GE(fd, 0);
        ASSERT_EQ(::ftruncate(fd, static_cast<off_t>(geo->totalSize)), 0);
        ASSERT_EQ(::fcntl(fd, F_ADD_SEALS, all), 0);
        EXPECT_EQ(FrameRingReader::openFd(fd).error().code, ErrorCode::ProtocolError);
    }
    // Not a memfd at all: a named shm ring (valid content!), a pipe, a socket, /dev/null.
    {
        const auto name = testName();
        auto w = FrameRingWriter::create(name, 16, 16, 2);
        ASSERT_TRUE(w);
        const int fd = ::shm_open(name.c_str(), O_RDWR | O_CLOEXEC, 0);
        ASSERT_GE(fd, 0);
        EXPECT_EQ(FrameRingReader::openFd(fd).error().code, ErrorCode::ProtocolError);
        EXPECT_TRUE(FrameRingReader::open(name));  // still fine by name
    }
    {
        int p[2];
        ASSERT_EQ(::pipe2(p, O_CLOEXEC), 0);
        EXPECT_FALSE(FrameRingReader::openFd(p[0]));
        ::close(p[1]);
        int sv[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv), 0);
        EXPECT_FALSE(FrameRingReader::openFd(sv[0]));
        ::close(sv[1]);
        EXPECT_FALSE(FrameRingReader::openFd(::open("/dev/null", O_RDWR | O_CLOEXEC)));
    }
    // A read-only descriptor of a valid sealed ring cannot back the control page.
    {
        auto w = FrameRingWriter::createMemfd(16, 16, 2);
        ASSERT_TRUE(w);
        const std::string path = "/proc/self/fd/" + std::to_string(w->fd());
        const int ro = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        ASSERT_GE(ro, 0);
        EXPECT_EQ(FrameRingReader::openFd(ro).error().code, ErrorCode::PermissionDenied);
    }
    EXPECT_EQ(FrameRingReader::openFd(-1).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(openFdCount(), before) << "openFd must consume the fd on every path";
}

TEST(FrameRingMemfd, FdSurvivesPassingToAnotherProcessAndWriterExit) {
    int sv[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv), 0);
    const std::uint32_t W = 40, H = 24;

    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        // Child = worker: create the ring, publish, hand the fd over, wait for the go-ahead, publish a
        // second frame the reader has to see through the passed fd, then die without any cleanup.
        ::close(sv[0]);
        auto w = FrameRingWriter::createMemfd(W, H, 3);
        if (!w)
            ::_exit(10);
        fill(w->beginFrame(BeginMode::Discard), valueFor(1));
        if (!w->publish({}, true))
            ::_exit(11);
        if (!sendOneFd(sv[1], w->fd()))
            ::_exit(12);
        char go = 0;
        if (::read(sv[1], &go, 1) != 1)
            ::_exit(13);
        fill(w->beginFrame(BeginMode::Discard), valueFor(2));
        if (!w->publish({}, true))
            ::_exit(14);
        if (::write(sv[1], "d", 1) != 1)
            ::_exit(15);
        ::_exit(0);  // no destructors: like a crashed/killed worker
    }
    ::close(sv[1]);
    const int fd = recvOneFd(sv[0]);
    ASSERT_GE(fd, 0);
    // The receiving process cannot shrink it either.
    errno = 0;
    EXPECT_EQ(::ftruncate(fd, 0), -1);
    EXPECT_EQ(errno, EPERM);

    auto r = FrameRingReader::openFd(fd);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->geometry().width, W);
    auto v = r->acquireLatest();
    ASSERT_TRUE(v);
    EXPECT_EQ(v->sequence, 1u);
    EXPECT_TRUE(allEqual(v->pixels, valueFor(1)));
    EXPECT_TRUE(r->release());

    ASSERT_EQ(::write(sv[0], "g", 1), 1);
    char done = 0;
    ASSERT_EQ(::read(sv[0], &done, 1), 1);
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    ::close(sv[0]);

    // The writer process is gone; the mapping (and a late re-acquire) must still be fully readable.
    v = r->acquireLatest();
    ASSERT_TRUE(v);
    EXPECT_EQ(v->sequence, 2u);
    EXPECT_TRUE(allEqual(v->pixels, valueFor(2)));
    EXPECT_TRUE(r->stillValid());
    EXPECT_TRUE(r->release());
    v = r->acquireLatest(AcquireMode::AllowRepeat);
    ASSERT_TRUE(v);
    EXPECT_TRUE(allEqual(v->pixels, valueFor(2)));
    EXPECT_EQ(r->tornFrames(), 0u);
}

TEST(FrameRingMemfd, RelayCheckDoesNotConsume) {
    auto w = FrameRingWriter::createMemfd(16, 16, 2);
    ASSERT_TRUE(w);
    const auto bytes = w->geometry().totalSize;
    EXPECT_TRUE(checkRingFd(w->fd()));
    EXPECT_TRUE(checkRingFd(w->fd(), bytes));
    EXPECT_EQ(checkRingFd(w->fd(), bytes + 4096).error().code, ErrorCode::ProtocolError);
    EXPECT_NE(::fcntl(w->fd(), F_GETFD), -1) << "checkRingFd must not close the fd";
    EXPECT_EQ(checkRingFd(-1).error().code, ErrorCode::InvalidArgument);
    const int unsealed = ::memfd_create("remotewm-test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    ASSERT_GE(unsealed, 0);
    ASSERT_EQ(::ftruncate(unsealed, static_cast<off_t>(bytes)), 0);
    EXPECT_EQ(checkRingFd(unsealed, bytes).error().code, ErrorCode::ProtocolError);
    ASSERT_EQ(::fcntl(unsealed, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL), 0);
    EXPECT_TRUE(checkRingFd(unsealed, bytes));  // header is the final reader's business
    ::close(unsealed);
    int p[2];
    ASSERT_EQ(::pipe2(p, O_CLOEXEC), 0);
    EXPECT_FALSE(checkRingFd(p[0]));
    ::close(p[0]);
    ::close(p[1]);
}

TEST(FrameRingMemfd, StressNoTornFrames) {
    for (std::uint32_t buffers : {2u, 3u})
        for (bool slow : {false, true}) {
            const auto res = solidStress(buffers, 20000, slow, true);
            EXPECT_EQ(res.errors, 0u);
            EXPECT_GT(res.framesRead, 0u);
        }
}

TEST(FrameRingMemfd, HostileHeaderStillRejected) {
    // The header table checks are shared with the named mode; spot-check through the fd path, with the
    // header corrupted by the (untrusted) writer after creation.
    auto w = FrameRingWriter::createMemfd(32, 32, 3);
    ASSERT_TRUE(w);
    void* raw = ::mmap(nullptr, kControlOffset, PROT_READ | PROT_WRITE, MAP_SHARED, w->fd(), 0);
    ASSERT_NE(raw, MAP_FAILED);
    auto* h = static_cast<layout::RingHeader*>(raw);
    const auto good = h->height;
    h->height = kMaxDimension;  // would make the mapping far larger than the object
    EXPECT_EQ(FrameRingReader::openFd(w->dupFd().value_or(-1)).error().code, ErrorCode::ProtocolError);
    h->height = good;
    h->magic ^= 1;
    EXPECT_EQ(FrameRingReader::openFd(w->dupFd().value_or(-1)).error().code, ErrorCode::ProtocolError);
    h->magic ^= 1;
    EXPECT_TRUE(FrameRingReader::openFd(w->dupFd().value_or(-1)));
    ::munmap(raw, kControlOffset);
}

TEST(FrameRingNamed, OpenRequiresPrivateObjectOwnedByCaller) {
    const auto name = testName();
    auto w = FrameRingWriter::create(name, 16, 16, 2);
    ASSERT_TRUE(w);
    ASSERT_TRUE(FrameRingReader::open(name));
    const int fd = ::shm_open(name.c_str(), O_RDWR | O_CLOEXEC, 0);
    ASSERT_GE(fd, 0);
    for (mode_t mode : {mode_t{0660}, mode_t{0606}, mode_t{0640}, mode_t{0604}, mode_t{0666}}) {
        ASSERT_EQ(::fchmod(fd, mode), 0);
        auto r = FrameRingReader::open(name);
        ASSERT_FALSE(r) << "mode " << std::oct << mode;
        EXPECT_EQ(r.error().code, ErrorCode::PermissionDenied);
    }
    ASSERT_EQ(::fchmod(fd, 0600), 0);
    EXPECT_TRUE(FrameRingReader::open(name));
    ::close(fd);
    // (A foreign-uid object cannot be created without privileges; the st_uid comparison sits next to
    // the mode check exercised above.)
}
#endif
