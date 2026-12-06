#include "remotewm/seamless/frame_codec.h"

#include <zlib.h>

#include <algorithm>
#include <cstring>

namespace remotewm::seamless {

namespace {
constexpr std::uint64_t kMaxId = (1ull << 53) - 1;

std::unexpected<Error> bad(const char* m) {
    return fail(ErrorCode::ProtocolError, m);
}
std::unexpected<Error> tooBig(const char* m) {
    return fail(ErrorCode::ResourceExhausted, m);
}

// Bounds-checked little-endian reader over a payload.
class Reader {
public:
    explicit Reader(std::span<const std::byte> d) : d_(d) {}
    std::size_t left() const noexcept { return d_.size() - off_; }
    bool u8(std::uint8_t& v) noexcept {
        if (left() < 1)
            return false;
        v = static_cast<std::uint8_t>(d_[off_++]);
        return true;
    }
    bool u16(std::uint16_t& v) noexcept {
        if (left() < 2)
            return false;
        v = static_cast<std::uint16_t>(b(0) | (b(1) << 8));
        off_ += 2;
        return true;
    }
    bool u32(std::uint32_t& v) noexcept {
        if (left() < 4)
            return false;
        v = b(0) | (b(1) << 8) | (b(2) << 16) | (b(3) << 24);
        off_ += 4;
        return true;
    }
    bool u64(std::uint64_t& v) noexcept {
        std::uint32_t lo = 0, hi = 0;
        if (left() < 8 || !u32(lo) || !u32(hi))
            return false;
        v = (static_cast<std::uint64_t>(hi) << 32) | lo;
        return true;
    }
    bool bytes(std::size_t n, std::span<const std::byte>& out) noexcept {
        if (left() < n)
            return false;
        out = d_.subspan(off_, n);
        off_ += n;
        return true;
    }

private:
    std::uint32_t b(std::size_t i) const noexcept {
        return static_cast<std::uint32_t>(static_cast<std::uint8_t>(d_[off_ + i]));
    }
    std::span<const std::byte> d_;
    std::size_t off_ = 0;
};

void put16(std::string& s, std::uint32_t v) {
    s.push_back(static_cast<char>(v & 0xff));
    s.push_back(static_cast<char>((v >> 8) & 0xff));
}
void put32(std::string& s, std::uint32_t v) {
    put16(s, v & 0xffff);
    put16(s, v >> 16);
}
void set16(std::string& s, std::size_t at, std::uint32_t v) {
    s[at] = static_cast<char>(v & 0xff);
    s[at + 1] = static_cast<char>((v >> 8) & 0xff);
}
void set32(std::string& s, std::size_t at, std::uint32_t v) {
    set16(s, at, v & 0xffff);
    set16(s, at + 2, v >> 16);
}
void putHeader(std::string& s, BinaryType type) {
    s.push_back(static_cast<char>(kBinaryMagic0));
    s.push_back(static_cast<char>(kBinaryMagic1));
    s.push_back(static_cast<char>(type));
    s.push_back('\0');
    put32(s, 0);  // payload length, patched when the message is finished
}

// Inflates `in` into rows of `rowBytes` bytes, `stride` apart; the stream must produce exactly rows*rowBytes
// bytes and end there.
Status inflateRows(std::span<const std::byte> in, std::byte* dst, std::size_t stride, std::size_t rowBytes,
                   std::size_t rows) {
    if (in.size() > 0xffffffffu)
        return tooBig("compressed rect too large");
    z_stream z{};
    if (inflateInit(&z) != Z_OK)
        return fail(ErrorCode::Internal, "inflateInit failed");
    z.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(in.data()));
    z.avail_in = static_cast<uInt>(in.size());
    int rc = Z_OK;
    for (std::size_t row = 0; row < rows; ++row) {
        z.next_out = reinterpret_cast<Bytef*>(dst + row * stride);
        z.avail_out = static_cast<uInt>(rowBytes);
        while (z.avail_out > 0) {
            rc = inflate(&z, Z_NO_FLUSH);
            if (rc == Z_STREAM_END)
                break;
            if (rc != Z_OK) {
                inflateEnd(&z);
                return bad("corrupt compressed pixel data");
            }  // incl. Z_BUF_ERROR: input ran out
        }
        if (z.avail_out > 0) {
            inflateEnd(&z);
            return bad("compressed pixel data too short");
        }
        if (rc == Z_STREAM_END && row + 1 < rows) {
            inflateEnd(&z);
            return bad("compressed pixel data too short");
        }
    }
    if (rc != Z_STREAM_END) {
        // All pixels are there; the stream must end without producing anything more.
        Bytef extra[1];
        z.next_out = extra;
        z.avail_out = 1;
        rc = inflate(&z, Z_FINISH);
        if (rc != Z_STREAM_END || z.avail_out != 1) {
            inflateEnd(&z);
            return bad("compressed pixel data too long");
        }
    }
    const bool trailing = z.avail_in != 0;
    inflateEnd(&z);
    if (trailing)
        return bad("trailing bytes after compressed pixel data");
    return {};
}
}  // namespace

const char* toString(PixelEncoding e) noexcept {
    return e == PixelEncoding::Zlib ? "zlib" : "raw";
}
std::optional<PixelEncoding> pixelEncodingFromString(std::string_view s) noexcept {
    if (s == "raw")
        return PixelEncoding::Raw;
    if (s == "zlib")
        return PixelEncoding::Zlib;
    return std::nullopt;
}

Result<WindowFrameView> parseWindowFrame(std::span<const std::byte> payload, const FrameLimits& lim) {
    if (payload.size() > lim.maxBinaryMessageBytes)
        return tooBig("frame message too large");
    Reader r(payload);
    WindowFrameView f;
    std::uint16_t w = 0, h = 0, count = 0;
    if (!r.u64(f.window) || !r.u32(f.generation) || !r.u16(w) || !r.u16(h) || !r.u16(f.flags) || !r.u16(count))
        return bad("truncated frame header");
    if (f.window == 0 || f.window > kMaxId)
        return bad("frame window id out of range");
    if (f.generation == 0)
        return bad("frame generation must be >= 1");
    if ((f.flags & ~kFrameKnownFlags) != 0)
        return bad("unknown frame flags");
    if (w == 0 || h == 0)
        return bad("empty frame size");
    if (w > lim.maxWindowDimension || h > lim.maxWindowDimension)
        return tooBig("frame dimension exceeds limit");
    if (static_cast<std::uint64_t>(w) * h > lim.maxWindowPixels)
        return tooBig("frame area exceeds limit");
    if (count > lim.maxRectsPerMessage)
        return tooBig("too many rects in frame message");
    f.width = w;
    f.height = h;
    f.rects.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
        std::uint16_t x = 0, y = 0, rw = 0, rh = 0;
        std::uint8_t enc = 0, p0 = 0, p1 = 0, p2 = 0;
        std::uint32_t len = 0;
        if (!r.u16(x) || !r.u16(y) || !r.u16(rw) || !r.u16(rh) || !r.u8(enc) || !r.u8(p0) || !r.u8(p1) || !r.u8(p2) ||
            !r.u32(len))
            return bad("truncated rect header");
        if (p0 != 0 || p1 != 0 || p2 != 0)
            return bad("rect padding not zero");
        if (rw == 0 || rh == 0)
            return bad("empty rect");
        if (static_cast<std::uint32_t>(x) + rw > f.width || static_cast<std::uint32_t>(y) + rh > f.height)
            return bad("rect outside frame");
        if (enc != static_cast<std::uint8_t>(PixelEncoding::Raw) &&
            enc != static_cast<std::uint8_t>(PixelEncoding::Zlib))
            return bad("unknown pixel encoding");
        const std::uint64_t rawBytes = static_cast<std::uint64_t>(rw) * rh * 4;
        if (enc == static_cast<std::uint8_t>(PixelEncoding::Raw) && len != rawBytes)
            return bad("raw rect length mismatch");
        if (len == 0)
            return bad("empty rect data");
        FrameRectView v;
        v.rect = Rect{x, y, rw, rh};
        v.encoding = static_cast<PixelEncoding>(enc);
        if (!r.bytes(len, v.data))
            return bad("truncated rect data");
        f.rects.push_back(v);
    }
    if (r.left() != 0)
        return bad("trailing bytes after frame");
    return f;
}

Status decodeRect(const FrameRectView& v, std::byte* dst, std::size_t dstStride) {
    if (!dst || v.rect.w <= 0 || v.rect.h <= 0)
        return fail(ErrorCode::InvalidArgument, "bad rect destination");
    const std::size_t rowBytes = static_cast<std::size_t>(v.rect.w) * 4, rows = static_cast<std::size_t>(v.rect.h);
    if (dstStride < rowBytes)
        return fail(ErrorCode::InvalidArgument, "destination stride too small");
    if (v.encoding == PixelEncoding::Raw) {
        if (v.data.size() != rowBytes * rows)
            return bad("raw rect length mismatch");
        for (std::size_t row = 0; row < rows; ++row)
            std::memcpy(dst + row * dstStride, v.data.data() + row * rowBytes, rowBytes);
        return {};
    }
    return inflateRows(v.data, dst, dstStride, rowBytes, rows);
}

Result<CursorImage> parseCursor(std::span<const std::byte> payload, const FrameLimits& lim) {
    Reader r(payload);
    CursorImage c;
    std::uint16_t w = 0, h = 0, hx = 0, hy = 0;
    std::uint8_t enc = 0, p0 = 0, p1 = 0, p2 = 0;
    std::uint32_t len = 0;
    if (!r.u32(c.serial) || !r.u16(w) || !r.u16(h) || !r.u16(hx) || !r.u16(hy) || !r.u8(enc) || !r.u8(p0) ||
        !r.u8(p1) || !r.u8(p2) || !r.u32(len))
        return bad("truncated cursor header");
    if (p0 != 0 || p1 != 0 || p2 != 0)
        return bad("cursor padding not zero");
    if (w == 0 || h == 0)
        return bad("empty cursor");
    if (w > lim.maxCursorDimension || h > lim.maxCursorDimension)
        return tooBig("cursor exceeds limit");
    if (hx >= w || hy >= h)
        return bad("cursor hotspot outside image");
    if (enc > static_cast<std::uint8_t>(PixelEncoding::Zlib))
        return bad("unknown pixel encoding");
    FrameRectView v;
    v.rect = Rect{0, 0, w, h};
    v.encoding = static_cast<PixelEncoding>(enc);
    if (len == 0 || !r.bytes(len, v.data))
        return bad("truncated cursor data");
    if (r.left() != 0)
        return bad("trailing bytes after cursor");
    c.width = w;
    c.height = h;
    c.hotX = hx;
    c.hotY = hy;
    c.bgra.resize(static_cast<std::size_t>(w) * h * 4);
    if (auto st = decodeRect(v, c.bgra.data(), static_cast<std::size_t>(w) * 4); !st)
        return std::unexpected(st.error());
    return c;
}

struct FrameEncoder::Deflater {
    z_stream z{};
    bool ok = false;
    Deflater() { ok = deflateInit(&z, 1) == Z_OK; }  // level 1: cheap, still collapses flat UI content
    ~Deflater() {
        if (ok)
            deflateEnd(&z);
    }
};

FrameEncoder::FrameEncoder(PixelEncoding encoding, FrameLimits limits)
    : encoding_(encoding), limits_(limits), deflater_(std::make_unique<Deflater>()) {}
FrameEncoder::~FrameEncoder() = default;

void FrameEncoder::begin(RemoteWindowId window, std::uint32_t generation, std::uint32_t width, std::uint32_t height,
                         std::uint16_t flags) {
    buf_.clear();
    rects_ = 0;
    width_ = width;
    height_ = height;
    flags_ = static_cast<std::uint16_t>(flags & ~kFrameEnd);
    putHeader(buf_, BinaryType::WindowFrame);
    put32(buf_, static_cast<std::uint32_t>(window & 0xffffffffu));
    put32(buf_, static_cast<std::uint32_t>(window >> 32));
    put32(buf_, generation);
    put16(buf_, width);
    put16(buf_, height);
    put16(buf_, flags_);
    put16(buf_, 0);  // rect count, patched in finish()
}

Status FrameEncoder::addRect(const Rect& rect, const std::byte* pixels, std::size_t stride) {
    if (buf_.empty())
        return fail(ErrorCode::InvalidArgument, "begin() not called");
    if (!pixels || rect.x < 0 || rect.y < 0 || rect.w <= 0 || rect.h <= 0 ||
        static_cast<std::uint64_t>(rect.x) + static_cast<std::uint64_t>(rect.w) > width_ ||
        static_cast<std::uint64_t>(rect.y) + static_cast<std::uint64_t>(rect.h) > height_)
        return fail(ErrorCode::InvalidArgument, "rect outside frame");
    if (rects_ >= limits_.maxRectsPerMessage)
        return fail(ErrorCode::InvalidArgument, "too many rects");
    const std::size_t rowBytes = static_cast<std::size_t>(rect.w) * 4, rows = static_cast<std::size_t>(rect.h);
    if (stride < rowBytes)
        return fail(ErrorCode::InvalidArgument, "stride too small");
    const std::size_t rawBytes = rowBytes * rows;
    if (payloadBytes() + kFrameRectHeaderBytes + rawBytes > limits_.maxBinaryMessageBytes)
        return fail(ErrorCode::InvalidArgument, "message size cap exceeded");

    PixelEncoding used = PixelEncoding::Raw;
    if (encoding_ == PixelEncoding::Zlib && deflater_->ok && rawBytes >= 64) {
        z_stream& z = deflater_->z;
        deflateReset(&z);
        // Give up (store raw) as soon as the compressed form would not be smaller than the raw one.
        scratch_.resize(rawBytes);
        z.next_out = reinterpret_cast<Bytef*>(scratch_.data());
        z.avail_out = static_cast<uInt>(std::min<std::size_t>(rawBytes - 1, 0xffffffffu));
        bool fits = true;
        for (std::size_t row = 0; row < rows && fits; ++row) {
            z.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(pixels + row * stride));
            z.avail_in = static_cast<uInt>(rowBytes);
            const int flush = row + 1 == rows ? Z_FINISH : Z_NO_FLUSH;
            const int rc = deflate(&z, flush);
            fits = flush == Z_FINISH ? rc == Z_STREAM_END : (rc == Z_OK && z.avail_in == 0);
        }
        if (fits) {
            used = PixelEncoding::Zlib;
            scratch_.resize(rawBytes - 1 - z.avail_out);
        }
    }
    put16(buf_, static_cast<std::uint32_t>(rect.x));
    put16(buf_, static_cast<std::uint32_t>(rect.y));
    put16(buf_, static_cast<std::uint32_t>(rect.w));
    put16(buf_, static_cast<std::uint32_t>(rect.h));
    buf_.push_back(static_cast<char>(used));
    buf_.append(3, '\0');
    if (used == PixelEncoding::Zlib) {
        put32(buf_, static_cast<std::uint32_t>(scratch_.size()));
        buf_.append(scratch_);
    } else {
        put32(buf_, static_cast<std::uint32_t>(rawBytes));
        for (std::size_t row = 0; row < rows; ++row)
            buf_.append(reinterpret_cast<const char*>(pixels + row * stride), rowBytes);
    }
    ++rects_;
    return {};
}

std::string FrameEncoder::finish(bool endOfFrame) {
    if (buf_.empty())
        return {};
    set32(buf_, 4, static_cast<std::uint32_t>(buf_.size() - kBinaryHeaderBytes));
    set16(buf_, kBinaryHeaderBytes + 16, static_cast<std::uint32_t>(flags_ | (endOfFrame ? kFrameEnd : 0)));
    set16(buf_, kBinaryHeaderBytes + 18, static_cast<std::uint32_t>(rects_));
    std::string out;
    out.swap(buf_);
    rects_ = 0;
    return out;
}

std::string encodeCursor(const CursorImage& c, PixelEncoding encoding, const FrameLimits& lim) {
    if (c.width == 0 || c.height == 0 || c.width > lim.maxCursorDimension || c.height > lim.maxCursorDimension ||
        c.hotX >= c.width || c.hotY >= c.height || c.bgra.size() != static_cast<std::size_t>(c.width) * c.height * 4)
        return {};
    std::string data;
    PixelEncoding used = PixelEncoding::Raw;
    if (encoding == PixelEncoding::Zlib) {
        uLongf n = compressBound(static_cast<uLong>(c.bgra.size()));
        data.resize(n);
        if (compress2(reinterpret_cast<Bytef*>(data.data()), &n, reinterpret_cast<const Bytef*>(c.bgra.data()),
                      static_cast<uLong>(c.bgra.size()), 1) == Z_OK &&
            n < c.bgra.size()) {
            data.resize(n);
            used = PixelEncoding::Zlib;
        }
    }
    if (used == PixelEncoding::Raw)
        data.assign(reinterpret_cast<const char*>(c.bgra.data()), c.bgra.size());
    std::string s;
    putHeader(s, BinaryType::Cursor);
    put32(s, c.serial);
    put16(s, c.width);
    put16(s, c.height);
    put16(s, c.hotX);
    put16(s, c.hotY);
    s.push_back(static_cast<char>(used));
    s.append(3, '\0');
    put32(s, static_cast<std::uint32_t>(data.size()));
    s.append(data);
    set32(s, 4, static_cast<std::uint32_t>(s.size() - kBinaryHeaderBytes));
    return s;
}

void StreamFramer::setFailed(ErrorCode code, const char* message) {
    failed_ = true;
    error_ = Error{code, message};
    buf_.clear();
    pos_ = scanned_ = 0;
}

Status StreamFramer::feed(std::string_view bytes) {
    if (failed_)
        return std::unexpected(error_);
    if (pos_ > 0 && pos_ == buf_.size()) {
        buf_.clear();
        pos_ = scanned_ = 0;
    }
    buf_.append(bytes);
    return {};
}

std::optional<StreamFramer::Item> StreamFramer::next() {
    while (!failed_) {
        // Message boundary: skip line terminators left over from the previous line / blank lines.
        while (pos_ < buf_.size() && (buf_[pos_] == '\n' || buf_[pos_] == '\r'))
            ++pos_;
        if (scanned_ < pos_)
            scanned_ = pos_;
        const std::size_t avail = buf_.size() - pos_;
        if (avail == 0)
            break;
        if (binary_ && static_cast<std::uint8_t>(buf_[pos_]) == kBinaryMagic0) {
            if (avail < kBinaryHeaderBytes)
                break;
            const auto* h = reinterpret_cast<const std::uint8_t*>(buf_.data() + pos_);
            if (h[1] != kBinaryMagic1 || h[3] != 0) {
                setFailed(ErrorCode::ProtocolError, "bad binary message header");
                return std::nullopt;
            }
            const std::size_t len = static_cast<std::size_t>(h[4]) | (static_cast<std::size_t>(h[5]) << 8) |
                                    (static_cast<std::size_t>(h[6]) << 16) | (static_cast<std::size_t>(h[7]) << 24);
            if (len > maxBinary_) {
                setFailed(ErrorCode::ResourceExhausted, "binary message exceeds maximum size");
                return std::nullopt;
            }
            if (avail < kBinaryHeaderBytes + len)
                break;
            BinaryMessage m;
            m.type = h[2];
            m.payload.assign(buf_, pos_ + kBinaryHeaderBytes, len);
            pos_ += kBinaryHeaderBytes + len;
            scanned_ = pos_;
            return Item{std::move(m)};
        }
        const std::size_t nl = buf_.find('\n', scanned_);
        if (nl == std::string::npos) {
            scanned_ = buf_.size();
            if (avail > maxLine_) {
                setFailed(ErrorCode::ResourceExhausted, "line exceeds maximum message size");
                return std::nullopt;
            }
            break;
        }
        std::string line = buf_.substr(pos_, nl - pos_);
        pos_ = scanned_ = nl + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() > maxLine_) {
            setFailed(ErrorCode::ResourceExhausted, "line exceeds maximum message size");
            return std::nullopt;
        }
        if (!line.empty())
            return Item{std::move(line)};
    }
    if (!failed_ && pos_ > 0) {  // compact: keep only the incomplete tail
        buf_.erase(0, pos_);
        scanned_ -= pos_;
        pos_ = 0;
    }
    return std::nullopt;
}

}  // namespace remotewm::seamless
