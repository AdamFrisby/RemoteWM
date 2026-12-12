// Shared-memory framebuffer ring (design §24.3, §24.4, §24.6, §33.5).
//
// One shared object per surface. Exactly ONE writer (protocol worker) and ONE reader (shell) per ring.
//
// ── Backing object: two modes ────────────────────────────────────────────────────────────────────
//   * Sealed memfd (THE CONTRACT for worker <-> core <-> shell, security review 2026-12-05 finding 4):
//     FrameRingWriter::createMemfd() makes an anonymous memfd (MFD_CLOEXEC|MFD_ALLOW_SEALING), sizes it
//     once and applies F_SEAL_SHRINK|F_SEAL_GROW|F_SEAL_SEAL. The object can therefore never be truncated
//     or resized by anybody, and the seal set can never change: a mapping of it cannot SIGBUS. The fd is
//     passed over the IPC socket (SCM_RIGHTS, remotewm::ipc::Connection::sendWithFds); there is no name in any
//     namespace, nothing to unlink, and nothing another process can open by guessing.
//     FrameRingReader::openFd() refuses any fd that is not a memfd carrying all three seals, or whose
//     size differs from the size implied by its (validated) header.
//   * Named POSIX shm (legacy; tests and local tools only): FrameRingWriter::create(name, ...) /
//     FrameRingReader::open(name). Cannot be sealed (a hostile writer may ftruncate and SIGBUS the
//     reader). open() only accepts objects owned by the calling uid with no group/other permission bits.
//
//   Control page choice: ONE object, as before. The reader maps header + pixels PROT_READ and only the
//   64 KiB control region PROT_READ|PROT_WRITE (it must pin slots / acknowledge frames), so the lock-free
//   protocol and the layout are identical in both modes. F_SEAL_WRITE is deliberately not applied (the
//   writer needs writable mappings); the fd the reader holds is therefore technically writable, which
//   matters only if the *reader* is hostile, and the writer already treats everything the reader can
//   legitimately write (the control region) as untrusted hints.
//
// ── Object layout ────────────────────────────────────────────────────────────────────────────────
//   [0, 64K)        RingHeader   geometry (immutable after create) + publishedFrame/droppedFrames
//                                + per-slot SlotMeta. Written only by the writer; reader maps it PROT_READ.
//   [64K, 128K)     RingControl  `state` word + acknowledgedFrame. The only region the reader maps
//                                PROT_READ|PROT_WRITE (it must pin slots and acknowledge frames).
//   [128K, ...)     bufferCount pixel buffers, each `stride*height` bytes, spaced `slotSpacing`
//                                (page-rounded). Reader maps them PROT_READ.
//   Region offsets are fixed 64 KiB multiples so they are valid mmap offsets for any page size <= 64K.
//
// ── Lock-free protocol (never blocks, latest-wins, no queue) ─────────────────────────────────────
//   RingControl::state (one atomic u64) = { latest slot (bits 0-7, 0xFF none),
//                                           pinned slot (bits 8-15, 0xFF none), FRESH (bit 16) }.
//   * Only the writer changes `latest`; only the reader changes `pinned`; every change is a CAS on the
//     same word, so "reader pins slot X" and "writer withdraws slot X" are linearised.
//   * The reader can only ever pin the slot that is `latest` at the instant of its CAS.
//   * Writer beginFrame(): picks a slot that is neither `latest` nor `pinned` (lock-free, no state change
//     needed: the reader cannot pin a non-latest slot). With 3 buffers such a slot always exists. With 2
//     buffers, if the reader pins one slot and the other holds the latest unconsumed frame, the writer
//     CASes `latest` -> none (withdrawing that frame; fails and retries if the reader pinned it first) and
//     then overwrites it: the oldest safe slot is overwritten, droppedFrames increases (§24.6).
//   * Writer publish(): writes SlotMeta, then CASes `latest = slot | FRESH`. If FRESH was still set the
//     previous frame was never consumed -> droppedFrames++.
//   * Reader acquireLatest(): CAS `pinned = latest`, clearing FRESH. release(): CAS `pinned = none`, then
//     stores acknowledgedFrame. Hence the writer never writes a buffer still in use by the reader.
//   * Torn-read detection (defence in depth against a buggy/hostile writer): every SlotMeta has a seqlock
//     `generation`, odd while the writer owns the slot. The reader records it at acquire (odd or changing
//     => frame rejected, tornFrames++) and re-checks in stillValid()/release().
//
// ── Damage semantics ─────────────────────────────────────────────────────────────────────────────
//   Because the reader may skip frames, the rects stored with frame N are the union of the damage of all
//   frames in (damageBaseSequence, N], where damageBaseSequence tracks the reader's last ACQUIRED frame
//   (bounded history; overflow => full). The reader exposes rects only if the last frame it acquired is
//   >= damageBaseSequence, otherwise FrameView::full is true. Rect count is capped at kMaxDirtyRects.
//   The writer side offers BeginMode::PreserveLatest, which brings the slot up to date with the latest
//   published frame (copying only the damage the slot missed), so workers can paint just the new damage.
//
// ── Trust model ──────────────────────────────────────────────────────────────────────────────────
//   The reader treats the writer as untrusted (§32.5): every header field is validated once at open()
//   against hard limits and the real object size, then cached; shared geometry is never re-read. Per-frame
//   metadata is bounds-checked and clamped. The writer likewise caches geometry and its own notion of
//   `latest`, and treats `pinned`/acknowledgedFrame from the reader as hints that cannot cause OOB access.
//   A hostile writer cannot shrink a sealed memfd ring (see above). The named mode keeps that gap.
//
// ── Resize ───────────────────────────────────────────────────────────────────────────────────────
//   Ring geometry is immutable. A resized remote desktop means a NEW ring (new memfd; in named mode a NEW
//   name, makeRingName(session, ++generation)); the worker announces it over IPC with a bumped generation,
//   the shell opens it and drops the old reader, the worker destroys the old writer. Existing mappings
//   stay valid until unmapped, so the hand-over is glitch-free.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/shared_texture.h"
#include "remotewm/base/result.h"
#include "remotewm/frame/dirty_rects.h"

namespace remotewm::frame {

enum class PixelFormat : std::uint16_t {
    Bgra8888 = 1,  // byte order B,G,R,A (little-endian 0xAARRGGBB), premultiplication unspecified
    Bgrx8888 = 2,  // byte order B,G,R,X; X is undefined, treat as opaque
};

inline constexpr std::uint32_t kRingMagic = 0x464D5752;  // "RWMF" little-endian
inline constexpr std::uint16_t kRingVersion = 1;
inline constexpr std::uint32_t kMaxDimension = 16384;
inline constexpr std::uint32_t kBytesPerPixel = 4;
inline constexpr std::uint32_t kMaxStride = kMaxDimension * kBytesPerPixel;
inline constexpr std::uint32_t kMinBuffers = 2;
inline constexpr std::uint32_t kMaxBuffers = 3;
inline constexpr std::uint32_t kControlOffset = 64 * 1024;
inline constexpr std::uint32_t kPixelsOffset = 128 * 1024;
inline constexpr std::uint64_t kSlotAlignment = 4096;

/// Wire layout of the shared object. Exposed for tests and diagnostics; use the Writer/Reader classes.
namespace layout {

inline constexpr std::uint8_t kNoSlot = 0xFF;
inline constexpr std::uint64_t kLatestMask = 0xFFull;
inline constexpr std::uint64_t kPinnedShift = 8;
inline constexpr std::uint64_t kPinnedMask = 0xFFull << kPinnedShift;
inline constexpr std::uint64_t kFreshBit = 1ull << 16;
inline constexpr std::uint64_t kInitialState = kLatestMask | kPinnedMask;  // latest none, pinned none

inline constexpr std::uint32_t kSlotFlagFull = 1u << 0;

struct SlotMeta {
    std::atomic<std::uint64_t> generation;  // seqlock: odd while the writer owns the slot
    std::uint64_t sequence;                 // frame sequence, starts at 1
    std::uint64_t timestampNs;              // CLOCK_MONOTONIC at publish (or caller supplied)
    std::uint64_t cursorSequence;           // cursor-state sequence this frame corresponds to
    std::uint64_t damageBaseSequence;       // rects cover changes in (damageBaseSequence, sequence]
    std::uint32_t flags;                    // kSlotFlagFull
    std::uint32_t rectCount;                // <= kMaxDirtyRects
    Rect rects[kMaxDirtyRects];
};

struct RingHeader {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t pixelFormat;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t stride;       // bytes per row, >= width*4, multiple of 4
    std::uint32_t bufferCount;  // 2..3
    std::uint32_t controlOffset;
    std::uint32_t pixelsOffset;
    std::uint64_t slotSpacing;                  // bytes between consecutive pixel buffers
    std::uint64_t totalSize;                    // pixelsOffset + slotSpacing * bufferCount
    std::atomic<std::uint64_t> publishedFrame;  // sequence of the newest published frame
    std::atomic<std::uint64_t> droppedFrames;   // frames overwritten before the reader consumed them
    SlotMeta slotMeta[kMaxBuffers];
    SharedTexture textures[kMaxBuffers];  // guarded by the same slot generation as the pixels
};

struct RingControl {
    std::atomic<std::uint64_t> state;
    std::atomic<std::uint64_t> acknowledgedFrame;  // written by the reader at release (upload done / dropped)
    std::atomic<std::uint64_t> acquiredFrame;      // written by the reader at acquire; writer's damage base hint
    std::atomic<std::uint64_t> gpuAck;             // last successful native texture import, zero for CPU
};

static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<std::uint64_t>) == 8);
static_assert(sizeof(RingHeader) <= kControlOffset);
static_assert(sizeof(RingControl) <= kPixelsOffset - kControlOffset);

}  // namespace layout

struct RingGeometry {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
    std::uint32_t bufferCount = 0;
    PixelFormat format = PixelFormat::Bgrx8888;
    std::uint64_t bufferBytes = 0;  // stride * height
    std::uint64_t slotSpacing = 0;
    std::uint64_t totalSize = 0;
};

/// Checked geometry computation shared by writer and reader. stride == 0 means width*4.
/// Fails with InvalidArgument / ResourceExhausted on zero or over-limit dimensions.
Result<RingGeometry> computeGeometry(std::uint32_t width, std::uint32_t height, std::uint32_t bufferCount,
                                     PixelFormat format = PixelFormat::Bgrx8888, std::uint32_t stride = 0);

/// "/remotewm-<session uuid hex>-<generation>". Use a new generation for every (re)size of a surface.
std::string makeRingName(const SessionId& session, std::uint64_t generation);
/// True for names acceptable to shm_open here: leading '/', no further '/', 2..200 chars, [A-Za-z0-9._-].
bool isValidRingName(std::string_view name) noexcept;
/// Removes a stale ring name (e.g. left by a crashed worker). NotFound is not an error.
Status unlinkRing(const std::string& name);

std::uint64_t monotonicNowNs() noexcept;

enum class BeginMode {
    PreserveLatest,  // slot is brought up to date with the latest published frame; paint only new damage
    Discard,         // slot content is unspecified; caller repaints everything (publish is forced full)
};

struct PublishInfo {
    std::uint64_t timestampNs = 0;  // 0 => monotonicNowNs()
    std::uint64_t cursorSequence = 0;
    SharedTexture texture{};
};

/// Seals every frame-ring memfd must carry (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL).
unsigned int requiredRingSeals() noexcept;

/// Cheap relay-side check (remotewm-core) of a ring descriptor received from a worker, without mapping it:
/// a memfd carrying requiredRingSeals(), open read-write, whose size is within the legal range and, if
/// `announcedBytes` is non-zero, equal to it. Does NOT consume `fd` and does not look at the header
/// (the final reader, FrameRingReader::openFd, validates that). Same error codes as openFd.
Status checkRingFd(int fd, std::uint64_t announcedBytes = 0);

/// The descriptor core keeps and relays to the reader for a ring received from a worker. Consumes `fd`. POSIX: `fd`
/// itself (the seals already pin the size). Windows (ADR 0016): a duplicate carrying only map-read / map-write /
/// query rights (no WRITE_DAC, no SECTION_EXTEND_SIZE, no WRITE_OWNER), the original closed; -1 when that fails.
int readerRingFd(int fd) noexcept;

/// Worker side. Creates and owns the shared object. Not thread-safe (one producer thread), but safe
/// against a concurrent FrameRingReader in another thread/process.
class FrameRingWriter {
public:
    /// Sealed anonymous memfd ring (the production path). The writer keeps the fd open for its whole
    /// lifetime so it can be handed to peers at any time: pass fd() to
    /// remotewm::ipc::Connection::sendWithFds() (which duplicates it) or use dupFd().
    static Result<FrameRingWriter> createMemfd(std::uint32_t width, std::uint32_t height, std::uint32_t bufferCount = 3,
                                               PixelFormat format = PixelFormat::Bgrx8888, std::uint32_t stride = 0);

    /// Legacy named POSIX shm ring (tests / local tools). Unlinks the name on destruction.
    static Result<FrameRingWriter> create(std::string name, std::uint32_t width, std::uint32_t height,
                                          std::uint32_t bufferCount = 3, PixelFormat format = PixelFormat::Bgrx8888,
                                          std::uint32_t stride = 0);

    FrameRingWriter(FrameRingWriter&&) noexcept;
    FrameRingWriter& operator=(FrameRingWriter&&) noexcept;
    FrameRingWriter(const FrameRingWriter&) = delete;
    FrameRingWriter& operator=(const FrameRingWriter&) = delete;
    ~FrameRingWriter();

    /// Returns the writable pixel buffer (stride*height bytes) of a slot the reader is not using.
    /// Never blocks. Calling it again before publish() returns the same buffer.
    std::span<std::byte> beginFrame(BeginMode mode = BeginMode::PreserveLatest);

    /// Publishes the buffer obtained from beginFrame(). `dirtyRects` are relative to the previously
    /// published frame; they are clamped/coalesced/capped. `full` (or the first frame, or Discard mode)
    /// marks the whole frame damaged. Fails with InvalidArgument if beginFrame() was not called.
    Status publish(std::span<const Rect> dirtyRects, bool full = false, const PublishInfo& info = {});

    /// Named mode: the shm name. Memfd mode: empty.
    const std::string& name() const noexcept { return name_; }
    /// Memfd mode: the sealed memfd, owned by the writer (do NOT close; valid until destruction).
    /// Named mode: -1.
    int fd() const noexcept { return fd_; }
    bool isMemfd() const noexcept { return fd_ >= 0; }
    /// New descriptor (O_CLOEXEC) for the sealed memfd, owned by the caller. Unsupported in named mode.
    Result<int> dupFd() const;
    const RingGeometry& geometry() const noexcept { return geo_; }
    std::uint32_t width() const noexcept { return geo_.width; }
    std::uint32_t height() const noexcept { return geo_.height; }
    std::uint32_t stride() const noexcept { return geo_.stride; }
    std::uint64_t publishedFrame() const noexcept { return lastSequence_; }
    std::uint8_t writingSlot() const noexcept { return current_; }
    bool gpuReady() const noexcept {
        const auto ack = control_->gpuAck.load(std::memory_order_acquire);
        return ack && ack <= lastSequence_ && lastSequence_ - ack < geo_.bufferCount;
    }
    std::uint64_t acknowledgedFrame() const noexcept;  // reader hint, clamped to publishedFrame()
    std::uint64_t droppedFrames() const noexcept { return dropped_; }

    /// Stop unlinking on destruction (e.g. ownership of the name handed elsewhere).
    void releaseName() noexcept { unlinkOnDestroy_ = false; }

private:
    FrameRingWriter() = default;
    static Result<FrameRingWriter> adopt(int fd, bool keepFd, std::string name, const RingGeometry& geo);
    void destroy() noexcept;
    std::byte* slotPixels(std::uint32_t slot) const noexcept;
    void countDrop() noexcept;

    struct HistoryEntry {
        std::uint64_t sequence;
        Damage damage;
    };

    std::string name_;
    int fd_ = -1;  // memfd mode only
#ifdef _WIN32
    int nameHandle_ = -1;  // named mode on Windows: a named section disappears with its last handle (ADR 0016)
#endif
    RingGeometry geo_{};
    void* map_ = nullptr;
    std::size_t mapSize_ = 0;
    layout::RingHeader* header_ = nullptr;
    layout::RingControl* control_ = nullptr;
    bool unlinkOnDestroy_ = false;

    std::uint8_t latest_ = layout::kNoSlot;   // newest published slot (content source)
    std::uint8_t current_ = layout::kNoSlot;  // slot between beginFrame and publish
    bool currentDiscard_ = false;
    std::uint64_t lastSequence_ = 0;
    std::uint64_t dropped_ = 0;
    bool slotWritten_[kMaxBuffers] = {};
    Damage slotStale_[kMaxBuffers];      // damage each slot is missing relative to latest
    std::vector<HistoryEntry> history_;  // per-frame damage newer than the reader's ack
};

/// A pinned frame. Valid until FrameRingReader::release(), the next successful acquireLatest(),
/// or destruction of the reader.
struct FrameView {
    std::span<const std::byte> pixels;  // stride * height bytes, read-only mapping
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
    PixelFormat format = PixelFormat::Bgrx8888;
    std::uint64_t sequence = 0;
    std::uint64_t timestampNs = 0;
    std::uint64_t cursorSequence = 0;
    bool full = false;             // upload everything; dirtyRects is empty
    std::vector<Rect> dirtyRects;  // clamped to bounds; relative to the previously acquired frame
    SharedTexture texture{};       // when gpuOnly is set, pixels are stale
};

enum class AcquireMode {
    NewOnly,      // nullopt unless a frame was published since the last acquire
    AllowRepeat,  // also re-acquire the current latest frame (returned as full)
};

/// Shell side. Single consumer. Pixels and header are mapped read-only.
class FrameRingReader {
public:
    /// Opens a ring received as a file descriptor (the production path). ALWAYS consumes `fd` (it is
    /// closed before returning, on success and on failure; the mappings keep the object alive).
    /// Rejects (ProtocolError) anything that is not a memfd sealed with at least requiredRingSeals(),
    /// any object whose size is not exactly the size implied by its header, and every header the named
    /// mode rejects. PermissionDenied if the fd is not open read-write (needed for the control page).
    static Result<FrameRingReader> openFd(int fd);

    /// Legacy named POSIX shm ring (tests / local tools). PermissionDenied unless the object is owned
    /// by the calling user and has no group/other permission bits.
    static Result<FrameRingReader> open(const std::string& name);

    FrameRingReader(FrameRingReader&&) noexcept;
    FrameRingReader& operator=(FrameRingReader&&) noexcept;
    FrameRingReader(const FrameRingReader&) = delete;
    FrameRingReader& operator=(const FrameRingReader&) = delete;
    ~FrameRingReader();

    /// Pins and returns the newest published frame (latest wins; intermediate frames are skipped).
    /// Implicitly releases/acknowledges a previously held frame when a new one is acquired; on nullopt
    /// with NewOnly a previously held frame stays pinned and valid.
    std::optional<FrameView> acquireLatest(AcquireMode mode = AcquireMode::NewOnly);

    /// True while the held frame has provably not been touched by the writer.
    bool stillValid() const noexcept;

    /// Unpins the held frame and acknowledges it (after upload or safe drop, §24.4 step 6).
    /// Returns false if nothing was held or the frame was torn (writer protocol violation) – the
    /// caller should then discard what it read and force a full upload of the next frame.
    bool release() noexcept;

    /// Next acquired frame is reported as full (e.g. the texture was recreated or an upload was skipped).
    void invalidateDamageHistory() noexcept { lastAcquired_ = 0; }

    const RingGeometry& geometry() const noexcept { return geo_; }
    std::uint64_t publishedFrame() const noexcept;  // writer's counter (untrusted, informational)
    std::uint64_t droppedFrames() const noexcept;   // writer's counter (untrusted, informational)
    std::uint64_t tornFrames() const noexcept { return torn_; }
    void acknowledgeTexture(std::uint64_t sequence) noexcept {
        control_->gpuAck.store(sequence, std::memory_order_release);
    }
    bool holdsFrame() const noexcept { return held_ != layout::kNoSlot; }

private:
    FrameRingReader() = default;
    static Result<FrameRingReader> openValidated(int fd, bool sealedMemfd);
    void destroy() noexcept;
    void unpin() noexcept;

    RingGeometry geo_{};
    const void* map_ = nullptr;  // whole object, PROT_READ
    std::size_t mapSize_ = 0;
    void* controlMap_ = nullptr;  // control region, PROT_READ|PROT_WRITE
    const layout::RingHeader* header_ = nullptr;
    layout::RingControl* control_ = nullptr;

    std::uint8_t held_ = layout::kNoSlot;
    std::uint64_t heldGeneration_ = 0;
    std::uint64_t heldSequence_ = 0;
    std::uint64_t lastAcquired_ = 0;
    std::uint64_t acked_ = 0;
    std::uint64_t torn_ = 0;
};

}  // namespace remotewm::frame
