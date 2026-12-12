#include "remotewm/frame/frame_ring.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

namespace remotewm::frame {

using layout::kFreshBit;
using layout::kLatestMask;
using layout::kNoSlot;
using layout::kPinnedMask;
using layout::kPinnedShift;

namespace {

constexpr std::size_t kMaxDamageHistory = 8;

#ifndef _WIN32
std::string errnoText(const char* what, int err) {
    return std::string(what) + ": " + std::strerror(err);
}
#endif

bool validFormat(std::uint16_t f) noexcept {
    return f == static_cast<std::uint16_t>(PixelFormat::Bgra8888) ||
           f == static_cast<std::uint16_t>(PixelFormat::Bgrx8888);
}

void copyRect(std::byte* dst, const std::byte* src, const RingGeometry& g, Rect r) noexcept {
    r = clampRect(r, g.width, g.height);
    if (r.empty())
        return;
    const std::size_t rowBytes = std::size_t{r.width} * kBytesPerPixel;
    for (std::uint32_t y = r.y; y < r.y + r.height; ++y) {
        const std::size_t off = std::size_t{y} * g.stride + std::size_t{r.x} * kBytesPerPixel;
        std::memcpy(dst + off, src + off, rowBytes);
    }
}

}  // namespace

std::uint64_t monotonicNowNs() noexcept {
#ifdef _WIN32
    // QueryPerformanceCounter is system-wide like CLOCK_MONOTONIC: worker and shell timestamps compare.
    static const std::uint64_t freq = [] {
        LARGE_INTEGER f;
        ::QueryPerformanceFrequency(&f);
        return static_cast<std::uint64_t>(f.QuadPart);
    }();
    LARGE_INTEGER c;
    ::QueryPerformanceCounter(&c);
    const auto ticks = static_cast<std::uint64_t>(c.QuadPart);
    return ticks / freq * 1'000'000'000ull + ticks % freq * 1'000'000'000ull / freq;
#else
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
#endif
}

Result<RingGeometry> computeGeometry(std::uint32_t width, std::uint32_t height, std::uint32_t bufferCount,
                                     PixelFormat format, std::uint32_t stride) {
    if (!validFormat(static_cast<std::uint16_t>(format)))
        return fail(ErrorCode::InvalidArgument, "frame ring: unknown pixel format");
    if (width == 0 || height == 0)
        return fail(ErrorCode::InvalidArgument, "frame ring: zero dimension");
    if (width > kMaxDimension || height > kMaxDimension)
        return fail(ErrorCode::ResourceExhausted, "frame ring: dimension exceeds 16384");
    if (bufferCount < kMinBuffers || bufferCount > kMaxBuffers)
        return fail(ErrorCode::InvalidArgument, "frame ring: bufferCount must be 2..3");
    const std::uint32_t minStride = width * kBytesPerPixel;  // <= 65536, cannot overflow
    if (stride == 0)
        stride = minStride;
    if (stride < minStride || stride > kMaxStride || stride % kBytesPerPixel != 0)
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid stride");

    RingGeometry g;
    g.width = width;
    g.height = height;
    g.stride = stride;
    g.bufferCount = bufferCount;
    g.format = format;
    // All bounded: stride <= 2^16, height <= 2^14 => bufferBytes <= 2^30; total < 2^32. Still checked.
    g.bufferBytes = std::uint64_t{stride} * height;
    g.slotSpacing = (g.bufferBytes + kSlotAlignment - 1) / kSlotAlignment * kSlotAlignment;
    std::uint64_t pixels = 0;
    if (__builtin_mul_overflow(g.slotSpacing, std::uint64_t{bufferCount}, &pixels) ||
        __builtin_add_overflow(pixels, std::uint64_t{kPixelsOffset}, &g.totalSize))
        return fail(ErrorCode::ResourceExhausted, "frame ring: size overflow");
#ifdef _WIN32
    using FileOffset = std::int64_t;  // section sizes are 64-bit; mingw's off_t is 32-bit
#else
    using FileOffset = off_t;
#endif
    if (g.totalSize > std::numeric_limits<std::size_t>::max() / 2 ||
        g.totalSize > static_cast<std::uint64_t>(std::numeric_limits<FileOffset>::max()))
        return fail(ErrorCode::ResourceExhausted, "frame ring: size not addressable");
    return g;
}

std::string makeRingName(const SessionId& session, std::uint64_t generation) {
    std::string name = "/remotewm-";
    for (char c : session.toString())
        if (c != '-')
            name.push_back(c);
    name.push_back('-');
    name += std::to_string(generation);
    return name;
}

bool isValidRingName(std::string_view name) noexcept {
    if (name.size() < 2 || name.size() > 200 || name.front() != '/')
        return false;
    for (char c : name.substr(1)) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                        c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return name != "/." && name != "/..";
}

#ifndef _WIN32
Status unlinkRing(const std::string& name) {
    if (!isValidRingName(name))
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid name");
    if (::shm_unlink(name.c_str()) != 0 && errno != ENOENT)
        return fail(ErrorCode::IoError, errnoText("shm_unlink", errno));
    return {};
}

// ───────────────────────────────────────────── writer ─────────────────────────────────────────────

unsigned int requiredRingSeals() noexcept {
    return F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
}

// Maps and initialises a freshly created, zero-filled object of exactly geo.totalSize bytes. Consumes
// `fd` unless keepFd (then the writer owns it). On failure the fd is closed; the caller unlinks names.
Result<FrameRingWriter> FrameRingWriter::adopt(int fd, bool keepFd, std::string name, const RingGeometry& geo) {
    void* map = ::mmap(nullptr, static_cast<std::size_t>(geo.totalSize), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int mapErr = errno;
    if (map == MAP_FAILED || !keepFd)
        ::close(fd);
    if (map == MAP_FAILED)
        return fail(mapErr == ENOMEM ? ErrorCode::ResourceExhausted : ErrorCode::IoError, errnoText("mmap", mapErr));

    FrameRingWriter w;
    w.name_ = std::move(name);
    w.fd_ = keepFd ? fd : -1;
    w.geo_ = geo;
    w.map_ = map;
    w.mapSize_ = static_cast<std::size_t>(geo.totalSize);
    // Object is zero-filled by ftruncate. Control first, magic last, so a racing reader never sees a
    // valid magic with an uninitialised state word.
    w.control_ = new (static_cast<std::byte*>(map) + kControlOffset) layout::RingControl{};
    w.control_->state.store(layout::kInitialState, std::memory_order_relaxed);
    w.control_->acknowledgedFrame.store(0, std::memory_order_relaxed);
    w.control_->gpuAck.store(0, std::memory_order_relaxed);
    w.control_->acquiredFrame.store(0, std::memory_order_relaxed);
    auto* h = new (map) layout::RingHeader{};
    h->version = kRingVersion;
    h->pixelFormat = static_cast<std::uint16_t>(geo.format);
    h->width = geo.width;
    h->height = geo.height;
    h->stride = geo.stride;
    h->bufferCount = geo.bufferCount;
    h->controlOffset = kControlOffset;
    h->pixelsOffset = kPixelsOffset;
    h->slotSpacing = geo.slotSpacing;
    h->totalSize = geo.totalSize;
    h->publishedFrame.store(0, std::memory_order_relaxed);
    h->droppedFrames.store(0, std::memory_order_relaxed);
    h->magic = kRingMagic;
    w.header_ = h;
    return w;
}

Result<FrameRingWriter> FrameRingWriter::createMemfd(std::uint32_t width, std::uint32_t height,
                                                     std::uint32_t bufferCount, PixelFormat format,
                                                     std::uint32_t stride) {
    auto geo = computeGeometry(width, height, bufferCount, format, stride);
    if (!geo)
        return std::unexpected(geo.error());

    // MFD_NOEXEC_SEAL (Linux >= 6.3): the object can never be made executable. Older kernels reject the
    // unknown flag with EINVAL; retry without it.
    int fd = -1;
#ifdef MFD_NOEXEC_SEAL
    fd = ::memfd_create("remotewm-frame-ring", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (fd < 0 && errno != EINVAL)
        return fail(ErrorCode::IoError, errnoText("memfd_create", errno));
#endif
    if (fd < 0)
        fd = ::memfd_create("remotewm-frame-ring", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        const int err = errno;
        return fail(err == ENOSYS ? ErrorCode::Unsupported
                                  : (err == EMFILE || err == ENFILE || err == ENOMEM ? ErrorCode::ResourceExhausted
                                                                                     : ErrorCode::IoError),
                    errnoText("memfd_create", err));
    }
    if (::ftruncate(fd, static_cast<off_t>(geo->totalSize)) != 0) {
        const int err = errno;
        ::close(fd);
        return fail(err == ENOSPC || err == ENOMEM ? ErrorCode::ResourceExhausted : ErrorCode::IoError,
                    errnoText("ftruncate", err));
    }
    // Size is final from here on: nobody (including us, or a later-compromised us) can shrink or grow
    // the object, or alter the seal set.
    if (::fcntl(fd, F_ADD_SEALS, static_cast<int>(requiredRingSeals())) != 0) {
        const int err = errno;
        ::close(fd);
        return fail(ErrorCode::IoError, errnoText("fcntl(F_ADD_SEALS)", err));
    }
    return adopt(fd, true, std::string{}, *geo);
}

Result<int> FrameRingWriter::dupFd() const {
    if (fd_ < 0)
        return fail(ErrorCode::Unsupported, "frame ring: not a memfd ring");
    const int d = ::fcntl(fd_, F_DUPFD_CLOEXEC, 0);
    if (d < 0) {
        const int err = errno;
        return fail(err == EMFILE ? ErrorCode::ResourceExhausted : ErrorCode::IoError, errnoText("dup", err));
    }
    return d;
}

Result<FrameRingWriter> FrameRingWriter::create(std::string name, std::uint32_t width, std::uint32_t height,
                                                std::uint32_t bufferCount, PixelFormat format, std::uint32_t stride) {
    if (!isValidRingName(name))
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid name");
    auto geo = computeGeometry(width, height, bufferCount, format, stride);
    if (!geo)
        return std::unexpected(geo.error());

    const int fd = ::shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int err = errno;
        return fail(err == EEXIST ? ErrorCode::AlreadyExists : ErrorCode::IoError, errnoText("shm_open", err));
    }
    if (::ftruncate(fd, static_cast<off_t>(geo->totalSize)) != 0) {
        const int err = errno;
        ::close(fd);
        ::shm_unlink(name.c_str());
        return fail(err == ENOSPC || err == ENOMEM ? ErrorCode::ResourceExhausted : ErrorCode::IoError,
                    errnoText("ftruncate", err));
    }
    const std::string unlinkName = name;
    auto w = adopt(fd, false, std::move(name), *geo);
    if (!w) {
        ::shm_unlink(unlinkName.c_str());
        return w;
    }
    w->unlinkOnDestroy_ = true;
    return w;
}
#else
#include "frame_ring_win_writer.inc"
#endif

FrameRingWriter::FrameRingWriter(FrameRingWriter&& o) noexcept {
    *this = std::move(o);
}

FrameRingWriter& FrameRingWriter::operator=(FrameRingWriter&& o) noexcept {
    if (this == &o)
        return *this;
    destroy();
    name_ = std::move(o.name_);
    fd_ = std::exchange(o.fd_, -1);
#ifdef _WIN32
    nameHandle_ = std::exchange(o.nameHandle_, -1);
#endif
    geo_ = o.geo_;
    map_ = std::exchange(o.map_, nullptr);
    mapSize_ = std::exchange(o.mapSize_, 0);
    header_ = std::exchange(o.header_, nullptr);
    control_ = std::exchange(o.control_, nullptr);
    unlinkOnDestroy_ = std::exchange(o.unlinkOnDestroy_, false);
    latest_ = o.latest_;
    current_ = o.current_;
    currentDiscard_ = o.currentDiscard_;
    lastSequence_ = o.lastSequence_;
    dropped_ = o.dropped_;
    for (std::uint32_t i = 0; i < kMaxBuffers; ++i) {
        slotWritten_[i] = o.slotWritten_[i];
        slotStale_[i] = std::move(o.slotStale_[i]);
    }
    history_ = std::move(o.history_);
    return *this;
}

FrameRingWriter::~FrameRingWriter() {
    destroy();
}

#ifndef _WIN32
void FrameRingWriter::destroy() noexcept {
    if (map_)
        ::munmap(map_, mapSize_);
    map_ = nullptr;
    header_ = nullptr;
    control_ = nullptr;
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = -1;
    if (unlinkOnDestroy_)
        ::shm_unlink(name_.c_str());
    unlinkOnDestroy_ = false;
}
#else
void FrameRingWriter::destroy() noexcept {
    if (map_)
        ::UnmapViewOfFile(map_);
    map_ = nullptr;
    header_ = nullptr;
    control_ = nullptr;
    if (fd_ != -1)
        ::CloseHandle(LongToHandle(fd_));
    fd_ = -1;
    if (nameHandle_ != -1)
        ::CloseHandle(LongToHandle(nameHandle_));
    nameHandle_ = -1;
    unlinkOnDestroy_ = false;  // named sections vanish with their last handle
}
#endif

std::byte* FrameRingWriter::slotPixels(std::uint32_t slot) const noexcept {
    return static_cast<std::byte*>(map_) + kPixelsOffset + geo_.slotSpacing * slot;
}

void FrameRingWriter::countDrop() noexcept {
    ++dropped_;
    header_->droppedFrames.store(dropped_, std::memory_order_relaxed);
}

std::uint64_t FrameRingWriter::acknowledgedFrame() const noexcept {
    if (!control_)
        return 0;
    return std::min(control_->acknowledgedFrame.load(std::memory_order_acquire), lastSequence_);
}

std::span<std::byte> FrameRingWriter::beginFrame(BeginMode mode) {
    if (!map_)
        return {};
    const std::size_t bytes = static_cast<std::size_t>(geo_.bufferBytes);
    if (current_ != kNoSlot) {
        if (mode == BeginMode::Discard)
            currentDiscard_ = true;
        return {slotPixels(current_), bytes};
    }

    std::uint8_t chosen = kNoSlot;
    std::uint64_t s = control_->state.load(std::memory_order_acquire);
    for (;;) {
        std::uint8_t pinned = static_cast<std::uint8_t>((s & kPinnedMask) >> kPinnedShift);
        if (pinned >= geo_.bufferCount)
            pinned = kNoSlot;  // untrusted reader value
        // Prefer a slot that is neither published-latest nor pinned. Safe without a state change: the
        // reader can only pin `latest`, and only we change `latest`.
        for (std::uint32_t i = 0; i < geo_.bufferCount; ++i) {
            if (i != pinned && i != latest_) {
                chosen = static_cast<std::uint8_t>(i);
                break;
            }
        }
        if (chosen != kNoSlot)
            break;
        // Two buffers, reader holds one, the other is the unconsumed latest: withdraw it atomically.
        const std::uint64_t ns = (s & ~(kLatestMask | kFreshBit)) | kNoSlot;
        if (control_->state.compare_exchange_weak(s, ns, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (s & kFreshBit)
                countDrop();
            chosen = latest_;
            break;
        }
        // CAS failed: the reader moved its pin (s reloaded) – retry; never blocks on the reader.
    }

    auto& meta = header_->slotMeta[chosen];
    meta.generation.store(meta.generation.load(std::memory_order_relaxed) | 1u, std::memory_order_release);
    current_ = chosen;
    currentDiscard_ = (mode == BeginMode::Discard);

    std::byte* dst = slotPixels(chosen);
    if (mode == BeginMode::PreserveLatest && latest_ != kNoSlot && chosen != latest_) {
        const std::byte* src = slotPixels(latest_);
        if (!slotWritten_[chosen] || slotStale_[chosen].full) {
            std::memcpy(dst, src, bytes);
        } else {
            for (const Rect& r : slotStale_[chosen].rects)
                copyRect(dst, src, geo_, r);
        }
        slotWritten_[chosen] = true;
        slotStale_[chosen] = Damage{};
    }
    return {dst, bytes};
}

Status FrameRingWriter::publish(std::span<const Rect> dirtyRects, bool full, const PublishInfo& info) {
    if (!map_ || current_ == kNoSlot)
        return fail(ErrorCode::InvalidArgument, "frame ring: publish without beginFrame");
    const std::uint8_t slot = current_;
    const std::uint64_t seq = lastSequence_ + 1;

    Damage damage = normalizeDamage(dirtyRects, full || currentDiscard_ || lastSequence_ == 0, geo_.width, geo_.height,
                                    kMaxDirtyRects);

    // Track what the other slots now miss relative to this (soon latest) frame.
    for (std::uint32_t i = 0; i < geo_.bufferCount; ++i) {
        if (i == slot)
            continue;
        if (slotWritten_[i])
            mergeDamage(slotStale_[i], damage, kMaxDirtyRects);
    }
    slotWritten_[slot] = true;
    slotStale_[slot] = Damage{};

    // Damage accumulated since the reader's last acquired frame (hint; clamped).
    const std::uint64_t ack = std::min(control_->acquiredFrame.load(std::memory_order_acquire), seq - 1);
    if (damage.full) {
        history_.clear();
    } else {
        std::erase_if(history_, [ack](const HistoryEntry& e) { return e.sequence <= ack; });
        while (history_.size() >= kMaxDamageHistory)
            history_.erase(history_.begin());
    }
    history_.push_back(HistoryEntry{seq, damage});
    Damage combined;
    for (const HistoryEntry& e : history_)
        mergeDamage(combined, e.damage, kMaxDirtyRects);
    const std::uint64_t base = history_.front().sequence - 1;

    auto& meta = header_->slotMeta[slot];
    header_->textures[slot] = info.texture;
    meta.sequence = seq;
    meta.timestampNs = info.timestampNs ? info.timestampNs : monotonicNowNs();
    meta.cursorSequence = info.cursorSequence;
    meta.damageBaseSequence = base;
    meta.flags = combined.full ? layout::kSlotFlagFull : 0u;
    const std::size_t n = combined.full ? 0 : std::min(combined.rects.size(), kMaxDirtyRects);
    meta.rectCount = static_cast<std::uint32_t>(n);
    for (std::size_t i = 0; i < n; ++i)
        meta.rects[i] = combined.rects[i];
    meta.generation.store((meta.generation.load(std::memory_order_relaxed) | 1u) + 1u, std::memory_order_release);

    header_->publishedFrame.store(seq, std::memory_order_release);

    std::uint64_t s = control_->state.load(std::memory_order_acquire);
    for (;;) {
        const std::uint64_t ns = (s & kPinnedMask) | slot | kFreshBit;
        if (control_->state.compare_exchange_weak(s, ns, std::memory_order_acq_rel, std::memory_order_acquire))
            break;
    }
    if ((s & kFreshBit) && latest_ != kNoSlot)
        countDrop();  // previous frame was never consumed

    latest_ = slot;
    current_ = kNoSlot;
    currentDiscard_ = false;
    lastSequence_ = seq;
    return {};
}

// ───────────────────────────────────────────── reader ─────────────────────────────────────────────

#ifndef _WIN32
Result<FrameRingReader> FrameRingReader::open(const std::string& name) {
    if (!isValidRingName(name))
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid name");
    // O_RDWR is required only for the small control region; everything else is mapped read-only.
    const int fd = ::shm_open(name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0);
    if (fd < 0) {
        const int err = errno;
        return fail(
            err == ENOENT ? ErrorCode::NotFound : (err == EACCES ? ErrorCode::PermissionDenied : ErrorCode::IoError),
            errnoText("shm_open", err));
    }
    // /dev/shm is a shared namespace: only trust objects this user created, readable by nobody else.
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int err = errno;
        ::close(fd);
        return fail(ErrorCode::IoError, errnoText("fstat", err));
    }
    if (st.st_uid != ::geteuid() || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        ::close(fd);
        return fail(ErrorCode::PermissionDenied, "frame ring: shm object not private to this user");
    }
    return openValidated(fd, false);
}

namespace {

// Seal / access-mode checks shared by checkRingFd and openFd. Does not consume fd.
Status checkSealedMemfd(int fd) {
    if (fd < 0)
        return fail(ErrorCode::InvalidArgument, "frame ring: invalid fd");
    // F_GET_SEALS fails with EINVAL on objects that do not support sealing (regular files, pipes, ...).
    // shm_open() objects and memfds created without MFD_ALLOW_SEALING report F_SEAL_SEAL alone, i.e.
    // "can never be sealed against shrinking": rejected by the mask check below.
    const int seals = ::fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return fail(errno == EBADF ? ErrorCode::InvalidArgument : ErrorCode::ProtocolError,
                    "frame ring: fd is not a sealable memfd");
    const auto required = static_cast<int>(requiredRingSeals());
    if ((seals & required) != required)
        return fail(ErrorCode::ProtocolError, "frame ring: memfd is not sealed against resizing");
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDWR)
        return fail(ErrorCode::PermissionDenied, "frame ring: fd not open read-write");
    return {};
}

}  // namespace

Status checkRingFd(int fd, std::uint64_t announcedBytes) {
    if (auto st = checkSealedMemfd(fd); !st)
        return st;
    struct stat st{};
    if (::fstat(fd, &st) != 0)
        return fail(ErrorCode::IoError, errnoText("fstat", errno));
    const auto maxGeo = computeGeometry(kMaxDimension, kMaxDimension, kMaxBuffers);
    const std::uint64_t maxSize = maxGeo ? maxGeo->totalSize : 0;
    if (!S_ISREG(st.st_mode) || st.st_size < static_cast<off_t>(kPixelsOffset) ||
        static_cast<std::uint64_t>(st.st_size) > maxSize)
        return fail(ErrorCode::ProtocolError, "frame ring: object size out of range");
    if (announcedBytes != 0 && static_cast<std::uint64_t>(st.st_size) != announcedBytes)
        return fail(ErrorCode::ProtocolError, "frame ring: object size differs from the announcement");
    return {};
}

Result<FrameRingReader> FrameRingReader::openFd(int fd) {
    if (auto st = checkSealedMemfd(fd); !st) {
        if (fd >= 0)
            ::close(fd);
        return std::unexpected(st.error());
    }
    return openValidated(fd, true);
}

// Consumes fd. `sealedMemfd`: the object can no longer change size, so the size must match exactly.
Result<FrameRingReader> FrameRingReader::openValidated(int fd, bool sealedMemfd) {
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int err = errno;
        ::close(fd);
        return fail(ErrorCode::IoError, errnoText("fstat", err));
    }
    const auto maxGeo = computeGeometry(kMaxDimension, kMaxDimension, kMaxBuffers);
    const std::uint64_t maxSize = maxGeo ? maxGeo->totalSize : 0;
    if (!S_ISREG(st.st_mode) || st.st_size < static_cast<off_t>(kPixelsOffset) ||
        static_cast<std::uint64_t>(st.st_size) > maxSize) {
        ::close(fd);
        return fail(ErrorCode::ProtocolError, "frame ring: object size out of range");
    }
    const std::uint64_t fileSize = static_cast<std::uint64_t>(st.st_size);

    // Stage 1: map only the header region and validate a private copy of every field.
    void* hmap = ::mmap(nullptr, kControlOffset, PROT_READ, MAP_SHARED, fd, 0);
    if (hmap == MAP_FAILED) {
        const int err = errno;
        ::close(fd);
        return fail(ErrorCode::IoError, errnoText("mmap header", err));
    }
    struct Snapshot {
        std::uint32_t magic, width, height, stride, bufferCount, controlOffset, pixelsOffset;
        std::uint16_t version, pixelFormat;
        std::uint64_t slotSpacing, totalSize;
    } snap{};
    {
        const auto* h = static_cast<const layout::RingHeader*>(hmap);
        snap.magic = h->magic;
        snap.version = h->version;
        snap.pixelFormat = h->pixelFormat;
        snap.width = h->width;
        snap.height = h->height;
        snap.stride = h->stride;
        snap.bufferCount = h->bufferCount;
        snap.controlOffset = h->controlOffset;
        snap.pixelsOffset = h->pixelsOffset;
        snap.slotSpacing = h->slotSpacing;
        snap.totalSize = h->totalSize;
    }
    ::munmap(hmap, kControlOffset);

    auto reject = [fd](const char* why) {
        ::close(fd);
        return fail(ErrorCode::ProtocolError, std::string("frame ring: ") + why);
    };
    if (snap.magic != kRingMagic)
        return reject("bad magic");
    if (snap.version != kRingVersion)
        return reject("unsupported version");
    if (!validFormat(snap.pixelFormat))
        return reject("unknown pixel format");
    auto geo = computeGeometry(snap.width, snap.height, snap.bufferCount, static_cast<PixelFormat>(snap.pixelFormat),
                               snap.stride);
    if (!geo || snap.stride == 0)
        return reject("invalid geometry");
    if (snap.controlOffset != kControlOffset || snap.pixelsOffset != kPixelsOffset)
        return reject("bad offsets");
    if (snap.slotSpacing != geo->slotSpacing || snap.totalSize != geo->totalSize)
        return reject("bad sizes");
    if (geo->totalSize > fileSize)
        return reject("object smaller than declared geometry");
    if (sealedMemfd && geo->totalSize != fileSize)
        return reject("object size differs from declared geometry");

    // Stage 2: real mappings, sized from the VALIDATED geometry (never from shared fields again).
    const std::size_t mapSize = static_cast<std::size_t>(geo->totalSize);
    void* map = ::mmap(nullptr, mapSize, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        const int err = errno;
        ::close(fd);
        return fail(err == ENOMEM ? ErrorCode::ResourceExhausted : ErrorCode::IoError, errnoText("mmap", err));
    }
    void* cmap = ::mmap(nullptr, kPixelsOffset - kControlOffset, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                        static_cast<off_t>(kControlOffset));
    const int cerr = errno;
    ::close(fd);
    if (cmap == MAP_FAILED) {
        ::munmap(map, mapSize);
        return fail(ErrorCode::IoError, errnoText("mmap control", cerr));
    }

    FrameRingReader r;
    r.geo_ = *geo;
    r.map_ = map;
    r.mapSize_ = mapSize;
    r.controlMap_ = cmap;
    r.header_ = static_cast<const layout::RingHeader*>(map);
    r.control_ = static_cast<layout::RingControl*>(cmap);
    return r;
}
#else
#include "frame_ring_win_reader.inc"
#endif

FrameRingReader::FrameRingReader(FrameRingReader&& o) noexcept {
    *this = std::move(o);
}

FrameRingReader& FrameRingReader::operator=(FrameRingReader&& o) noexcept {
    if (this == &o)
        return *this;
    destroy();
    geo_ = o.geo_;
    map_ = std::exchange(o.map_, nullptr);
    mapSize_ = std::exchange(o.mapSize_, 0);
    controlMap_ = std::exchange(o.controlMap_, nullptr);
    header_ = std::exchange(o.header_, nullptr);
    control_ = std::exchange(o.control_, nullptr);
    held_ = std::exchange(o.held_, kNoSlot);
    heldGeneration_ = o.heldGeneration_;
    heldSequence_ = o.heldSequence_;
    lastAcquired_ = o.lastAcquired_;
    acked_ = o.acked_;
    torn_ = o.torn_;
    return *this;
}

FrameRingReader::~FrameRingReader() {
    destroy();
}

#ifndef _WIN32
void FrameRingReader::destroy() noexcept {
    if (control_ && held_ != kNoSlot)
        release();
    if (controlMap_)
        ::munmap(controlMap_, kPixelsOffset - kControlOffset);
    if (map_)
        ::munmap(const_cast<void*>(map_), mapSize_);
    controlMap_ = nullptr;
    map_ = nullptr;
    header_ = nullptr;
    control_ = nullptr;
    held_ = kNoSlot;
}
#else
void FrameRingReader::destroy() noexcept {
    if (control_ && held_ != kNoSlot)
        release();
    if (controlMap_)
        ::UnmapViewOfFile(controlMap_);
    if (map_)
        ::UnmapViewOfFile(map_);
    controlMap_ = nullptr;
    map_ = nullptr;
    header_ = nullptr;
    control_ = nullptr;
    held_ = kNoSlot;
}
#endif

std::uint64_t FrameRingReader::publishedFrame() const noexcept {
    return header_ ? header_->publishedFrame.load(std::memory_order_acquire) : 0;
}

std::uint64_t FrameRingReader::droppedFrames() const noexcept {
    return header_ ? header_->droppedFrames.load(std::memory_order_relaxed) : 0;
}

void FrameRingReader::unpin() noexcept {
    std::uint64_t s = control_->state.load(std::memory_order_acquire);
    while (!control_->state.compare_exchange_weak(s, s | kPinnedMask, std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
    }
}

bool FrameRingReader::stillValid() const noexcept {
    if (!header_ || held_ == kNoSlot)
        return false;
    return header_->slotMeta[held_].generation.load(std::memory_order_acquire) == heldGeneration_;
}

bool FrameRingReader::release() noexcept {
    if (!control_ || held_ == kNoSlot)
        return false;
    const bool valid = stillValid();
    if (!valid)
        ++torn_;
    unpin();
    if (heldSequence_ > acked_) {
        acked_ = heldSequence_;
        control_->acknowledgedFrame.store(acked_, std::memory_order_release);
    }
    held_ = kNoSlot;
    return valid;
}

std::optional<FrameView> FrameRingReader::acquireLatest(AcquireMode mode) {
    if (!control_)
        return std::nullopt;

    std::uint8_t latest = kNoSlot;
    std::uint64_t s = control_->state.load(std::memory_order_acquire);
    for (;;) {
        latest = static_cast<std::uint8_t>(s & kLatestMask);
        if (latest >= geo_.bufferCount)
            return std::nullopt;  // none published (or garbage index)
        if (!(s & kFreshBit) && mode == AcquireMode::NewOnly)
            return std::nullopt;
        const std::uint64_t ns =
            (s & ~(kPinnedMask | kFreshBit)) | (static_cast<std::uint64_t>(latest) << kPinnedShift);
        if (control_->state.compare_exchange_weak(s, ns, std::memory_order_acq_rel, std::memory_order_acquire))
            break;
    }

    // The pin moved from the previously held slot (if any) to `latest` in one step: acknowledge the old one.
    if (held_ != kNoSlot && heldSequence_ > acked_) {
        acked_ = heldSequence_;
        control_->acknowledgedFrame.store(acked_, std::memory_order_release);
    }
    held_ = latest;

    const layout::SlotMeta& meta = header_->slotMeta[latest];
    const std::uint64_t g1 = meta.generation.load(std::memory_order_acquire);
    FrameView view;
    view.texture = header_->textures[latest];
    view.sequence = meta.sequence;
    view.timestampNs = meta.timestampNs;
    view.cursorSequence = meta.cursorSequence;
    const std::uint64_t base = meta.damageBaseSequence;
    const std::uint32_t flags = meta.flags;
    const std::uint32_t rectCount = meta.rectCount;
    const bool metaSane = rectCount <= kMaxDirtyRects && view.sequence != 0;
    if (metaSane) {
        view.dirtyRects.reserve(rectCount);
        for (std::uint32_t i = 0; i < rectCount; ++i) {
            const Rect c = clampRect(meta.rects[i], geo_.width, geo_.height);
            if (!c.empty())
                view.dirtyRects.push_back(c);
        }
    }
    const std::uint64_t g2 = meta.generation.load(std::memory_order_acquire);
    if ((g1 & 1u) || g1 != g2 || view.sequence == 0) {
        // Writer is (illegally) writing a published slot, or published garbage: reject.
        ++torn_;
        unpin();
        held_ = kNoSlot;
        lastAcquired_ = 0;
        return std::nullopt;
    }
    heldGeneration_ = g1;
    heldSequence_ = view.sequence;

    const bool rectsUsable = metaSane && !(flags & layout::kSlotFlagFull) && lastAcquired_ != 0 &&
                             lastAcquired_ >= base && lastAcquired_ < view.sequence;
    if (!rectsUsable) {
        view.full = true;
        view.dirtyRects.clear();
    }
    lastAcquired_ = view.sequence;
    control_->acquiredFrame.store(view.sequence, std::memory_order_release);

    view.width = geo_.width;
    view.height = geo_.height;
    view.stride = geo_.stride;
    view.format = geo_.format;
    view.pixels = {static_cast<const std::byte*>(map_) + kPixelsOffset + geo_.slotSpacing * latest,
                   static_cast<std::size_t>(geo_.bufferBytes)};
    return view;
}

int readerRingFd(int fd) noexcept {
#ifdef _WIN32
    if (fd == -1 || fd == 0)
        return -1;
    HANDLE out = nullptr;
    const BOOL ok =
        ::DuplicateHandle(::GetCurrentProcess(), LongToHandle(fd), ::GetCurrentProcess(), &out,
                          SECTION_MAP_READ | SECTION_MAP_WRITE | SECTION_QUERY, FALSE, DUPLICATE_CLOSE_SOURCE);
    return ok ? HandleToLong(out) : -1;
#else
    return fd;
#endif
}

}  // namespace remotewm::frame
