// Rich clipboard converters (design §16.5): every input is treated as hostile — offsets and
// sizes are bounds-checked with 64-bit arithmetic and outputs are capped.
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "remotewm/rdp/logic.h"

namespace remotewm::rdp {

namespace {

// ---------- HTML Format ----------
constexpr std::string_view kHtmlPrefix = "<html><body>\r\n<!--StartFragment-->";
constexpr std::string_view kHtmlSuffix = "<!--EndFragment-->\r\n</body></html>";

// Appends `in` as valid UTF-8 (invalid sequences -> U+FFFD, NULs dropped).
void appendSanitizedUtf8(std::string& out, std::string_view in) {
    const auto* p = reinterpret_cast<const unsigned char*>(in.data());
    const std::size_t n = in.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        if (c == 0) {
            ++i;
            continue;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        std::size_t len = 0;
        std::uint32_t cp = 0, min = 0;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
            min = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
            min = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
            min = 0x10000;
        }
        bool ok = len != 0 && i + len <= n;
        for (std::size_t k = 1; ok && k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80)
                ok = false;
            else
                cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (ok && (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)))
            ok = false;
        if (ok) {
            out.append(in.substr(i, len));
            i += len;
        } else {
            out.append("\xEF\xBF\xBD");
            ++i;
        }
    }
}

// Finds "Key:<digits>" at the start of a header line; returns the value or nullopt.
std::optional<std::int64_t> headerValue(std::string_view header, std::string_view key) {
    std::size_t pos = 0;
    while (pos < header.size()) {
        std::size_t eol = header.find_first_of("\r\n", pos);
        if (eol == std::string_view::npos)
            eol = header.size();
        std::string_view line = header.substr(pos, eol - pos);
        if (line.size() > key.size() + 1 && line.substr(0, key.size()) == key && line[key.size()] == ':') {
            std::string_view v = line.substr(key.size() + 1);
            bool neg = false;
            if (!v.empty() && v.front() == '-') {
                neg = true;
                v.remove_prefix(1);
            }
            if (v.empty() || v.size() > 18)
                return std::nullopt;
            std::int64_t n = 0;
            for (char ch : v) {
                if (ch < '0' || ch > '9')
                    return std::nullopt;
                n = n * 10 + (ch - '0');
            }
            return neg ? -n : n;
        }
        pos = eol + 1;
    }
    return std::nullopt;
}

// ---------- DIB ----------
std::uint32_t rd32(std::span<const std::uint8_t> b, std::size_t off) {
    return static_cast<std::uint32_t>(b[off]) | (static_cast<std::uint32_t>(b[off + 1]) << 8) |
           (static_cast<std::uint32_t>(b[off + 2]) << 16) | (static_cast<std::uint32_t>(b[off + 3]) << 24);
}
std::uint16_t rd16(std::span<const std::uint8_t> b, std::size_t off) {
    return static_cast<std::uint16_t>(b[off] | (b[off + 1] << 8));
}
void wr32(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b[off + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
}

struct Channel {
    std::uint32_t mask = 0;
    int shift = 0, bits = 0;
    void set(std::uint32_t m) {
        mask = m;
        shift = 0;
        bits = 0;
        if (!m)
            return;
        while (!((m >> shift) & 1u))
            ++shift;
        while (shift + bits < 32 && ((m >> (shift + bits)) & 1u))
            ++bits;
    }
    bool contiguous() const {
        return mask == 0 || (bits > 0 && (bits == 32 ? mask == 0xFFFFFFFFu : mask == (((1u << bits) - 1u) << shift)));
    }
    std::uint8_t get(std::uint32_t px) const {
        if (!mask)
            return 0;
        const std::uint32_t v = (px & mask) >> shift;
        if (bits >= 8)
            return static_cast<std::uint8_t>(v >> (bits - 8));
        // replicate the top bits to fill 8 bits
        std::uint32_t out = v << (8 - bits);
        for (int filled = bits; filled < 8; filled += bits)
            out |= out >> filled;
        return static_cast<std::uint8_t>(out & 0xFF);
    }
};

}  // namespace

Result<std::vector<std::uint8_t>> htmlToClipboardHtmlFormat(std::string_view fragment, std::size_t capBytes) {
    if (fragment.size() > capBytes)
        return fail(ErrorCode::ResourceExhausted, "HTML exceeds clipboard cap");
    std::string body;
    body.reserve(fragment.size());
    appendSanitizedUtf8(body, fragment);
    // Header with fixed-width (10 digit) offsets so its own length is known up front.
    char header[160];
    const int headerLen = std::snprintf(
        header, sizeof header,
        "Version:0.9\r\nStartHTML:%010d\r\nEndHTML:%010d\r\nStartFragment:%010d\r\nEndFragment:%010d\r\n", 0, 0, 0, 0);
    if (headerLen <= 0 || static_cast<std::size_t>(headerLen) >= sizeof header)
        return fail(ErrorCode::Internal, "header");
    const std::uint64_t startHtml = static_cast<std::uint64_t>(headerLen);
    const std::uint64_t startFragment = startHtml + kHtmlPrefix.size();
    const std::uint64_t endFragment = startFragment + body.size();
    const std::uint64_t endHtml = endFragment + kHtmlSuffix.size();
    if (endHtml + 1 > capBytes || endHtml > 999999999ull)
        return fail(ErrorCode::ResourceExhausted, "HTML exceeds clipboard cap");
    std::snprintf(
        header, sizeof header,
        "Version:0.9\r\nStartHTML:%010llu\r\nEndHTML:%010llu\r\nStartFragment:%010llu\r\nEndFragment:%010llu\r\n",
        static_cast<unsigned long long>(startHtml), static_cast<unsigned long long>(endHtml),
        static_cast<unsigned long long>(startFragment), static_cast<unsigned long long>(endFragment));
    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(endHtml) + 1);
    out.insert(out.end(), header, header + headerLen);
    out.insert(out.end(), kHtmlPrefix.begin(), kHtmlPrefix.end());
    out.insert(out.end(), body.begin(), body.end());
    out.insert(out.end(), kHtmlSuffix.begin(), kHtmlSuffix.end());
    out.push_back(0);
    return out;
}

Result<std::string> clipboardHtmlFormatToHtml(std::span<const std::uint8_t> data, std::size_t capBytes) {
    if (data.size() > capBytes)
        return fail(ErrorCode::ResourceExhausted, "HTML exceeds clipboard cap");
    std::string_view all(reinterpret_cast<const char*>(data.data()), data.size());
    // The description header is ASCII and precedes the first '<'; only look at a bounded prefix.
    std::string_view header = all.substr(0, std::min<std::size_t>(all.size(), 1024));
    if (const auto lt = header.find('<'); lt != std::string_view::npos)
        header = header.substr(0, lt);
    if (header.substr(0, 8) != "Version:")
        return fail(ErrorCode::ProtocolError, "not an HTML Format payload");
    auto range = [&](std::string_view a, std::string_view b) -> std::optional<std::pair<std::size_t, std::size_t>> {
        const auto s = headerValue(header, a), e = headerValue(header, b);
        if (!s || !e || *s < 0 || *e < *s || static_cast<std::uint64_t>(*e) > all.size())
            return std::nullopt;
        return std::pair{static_cast<std::size_t>(*s), static_cast<std::size_t>(*e)};
    };
    auto r = range("StartFragment", "EndFragment");
    if (!r)
        r = range("StartHTML", "EndHTML");
    if (!r)
        return fail(ErrorCode::ProtocolError, "HTML Format offsets missing or out of bounds");
    std::string_view frag = all.substr(r->first, r->second - r->first);
    // Some producers include the markers inside the fragment range.
    constexpr std::string_view kStart = "<!--StartFragment-->", kEnd = "<!--EndFragment-->";
    if (const auto p = frag.find(kStart); p != std::string_view::npos)
        frag = frag.substr(p + kStart.size());
    if (const auto p = frag.rfind(kEnd); p != std::string_view::npos)
        frag = frag.substr(0, p);
    std::string out;
    out.reserve(frag.size());
    appendSanitizedUtf8(out, frag);
    if (out.size() > capBytes)
        return fail(ErrorCode::ResourceExhausted, "HTML exceeds clipboard cap");
    return out;
}

Result<BgraImage> dibToBgra(std::span<const std::uint8_t> dib, std::uint64_t maxPixels) {
    if (dib.size() < 40)
        return fail(ErrorCode::ProtocolError, "DIB too short");
    const std::uint32_t headerSize = rd32(dib, 0);
    if (headerSize != 40 && headerSize != 52 && headerSize != 56 && headerSize != 108 && headerSize != 124)
        return fail(ErrorCode::Unsupported, "unsupported DIB header");
    if (headerSize > dib.size())
        return fail(ErrorCode::ProtocolError, "DIB header truncated");
    const auto w = static_cast<std::int32_t>(rd32(dib, 4));
    const auto hSigned = static_cast<std::int32_t>(rd32(dib, 8));
    const std::uint16_t planes = rd16(dib, 12), bpp = rd16(dib, 14);
    const std::uint32_t compression = rd32(dib, 16);
    const std::uint32_t clrUsed = rd32(dib, 32);
    if (w <= 0 || hSigned == 0 || hSigned == INT32_MIN || planes != 1)
        return fail(ErrorCode::ProtocolError, "invalid DIB dimensions");
    const bool topDown = hSigned < 0;
    const std::uint64_t width = static_cast<std::uint64_t>(w),
                        height = static_cast<std::uint64_t>(topDown ? -hSigned : hSigned);
    if (width > 32767 || height > 32767 || width * height > maxPixels)
        return fail(ErrorCode::ResourceExhausted, "DIB image too large");
    constexpr std::uint32_t kRgb = 0, kBitfields = 3, kAlphaBitfields = 6;
    if (compression != kRgb && compression != kBitfields && compression != kAlphaBitfields)
        return fail(ErrorCode::Unsupported, "compressed DIBs are not supported");
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)
        return fail(ErrorCode::Unsupported, "unsupported DIB bit depth");
    if (compression != kRgb && bpp != 16 && bpp != 32)
        return fail(ErrorCode::ProtocolError, "bitfields need 16 or 32 bpp");

    std::uint64_t offset = headerSize;
    Channel r, g, b, a;
    if (bpp == 16) {
        r.set(0x7C00);
        g.set(0x03E0);
        b.set(0x001F);
    } else {
        r.set(0x00FF0000u);
        g.set(0x0000FF00u);
        b.set(0x000000FFu);
    }
    bool explicitAlpha = false;
    if (compression != kRgb) {
        if (dib.size() < 40 + 12)
            return fail(ErrorCode::ProtocolError, "DIB masks truncated");
        // For a 40-byte header the masks follow it; for larger headers they are fields at the same offset.
        r.set(rd32(dib, 40));
        g.set(rd32(dib, 44));
        b.set(rd32(dib, 48));
        if (headerSize == 40) {
            offset += 12;
            if (compression == kAlphaBitfields) {
                if (dib.size() < 56)
                    return fail(ErrorCode::ProtocolError, "DIB masks truncated");
                a.set(rd32(dib, 52));
                offset += 4;
                explicitAlpha = a.mask != 0;
            }
        } else if (headerSize >= 56) {
            a.set(rd32(dib, 52));
            explicitAlpha = a.mask != 0;
        }
        if (!r.contiguous() || !g.contiguous() || !b.contiguous() || !a.contiguous() || !r.mask || !g.mask || !b.mask)
            return fail(ErrorCode::ProtocolError, "invalid DIB colour masks");
    } else if (bpp == 32) {
        if (headerSize >= 56 && rd32(dib, 52) == 0xFF000000u)
            explicitAlpha = true;
        a.set(0xFF000000u);  // undefined in BI_RGB; used only when some pixel has it non-zero
    }

    std::vector<std::uint8_t> palette;  // BGRX entries
    if (bpp <= 8) {
        const std::uint64_t maxEntries = 1ull << bpp;
        const std::uint64_t entries = clrUsed ? clrUsed : maxEntries;
        if (entries > maxEntries)
            return fail(ErrorCode::ProtocolError, "DIB palette too large");
        if (offset + entries * 4 > dib.size())
            return fail(ErrorCode::ProtocolError, "DIB palette truncated");
        palette.assign(dib.begin() + static_cast<std::ptrdiff_t>(offset),
                       dib.begin() + static_cast<std::ptrdiff_t>(offset + entries * 4));
        offset += entries * 4;
    } else if (clrUsed) {
        // optional colour table for >8bpp images: skip (bounded)
        if (clrUsed > 256 || offset + static_cast<std::uint64_t>(clrUsed) * 4 > dib.size())
            return fail(ErrorCode::ProtocolError, "DIB colour table out of bounds");
        offset += static_cast<std::uint64_t>(clrUsed) * 4;
    }
    const std::uint64_t stride = ((width * bpp + 31) / 32) * 4;
    if (offset > dib.size() || stride * height > dib.size() - offset)
        return fail(ErrorCode::ProtocolError, "DIB pixel data truncated");

    BgraImage img;
    img.width = static_cast<std::uint32_t>(width);
    img.height = static_cast<std::uint32_t>(height);
    img.bgra.resize(static_cast<std::size_t>(width * height * 4));
    bool anyAlpha = false;
    for (std::uint64_t y = 0; y < height; ++y) {
        const std::uint64_t srcRow = topDown ? y : height - 1 - y;
        const std::uint8_t* src = dib.data() + offset + srcRow * stride;
        std::uint8_t* dst = img.bgra.data() + y * width * 4;
        for (std::uint64_t x = 0; x < width; ++x, dst += 4) {
            if (bpp <= 8) {
                std::uint32_t idx;
                if (bpp == 8)
                    idx = src[x];
                else if (bpp == 4)
                    idx = (src[x / 2] >> ((x & 1) ? 0 : 4)) & 0x0F;
                else
                    idx = (src[x / 8] >> (7 - (x & 7))) & 0x01;
                if (static_cast<std::size_t>(idx) * 4 + 3 < palette.size()) {
                    dst[0] = palette[idx * 4];
                    dst[1] = palette[idx * 4 + 1];
                    dst[2] = palette[idx * 4 + 2];
                }  // out-of-range index: stays black
                dst[3] = 255;
            } else if (bpp == 24) {
                dst[0] = src[x * 3];
                dst[1] = src[x * 3 + 1];
                dst[2] = src[x * 3 + 2];
                dst[3] = 255;
            } else {
                const std::uint32_t px =
                    bpp == 16 ? rd16({src, static_cast<std::size_t>(stride)}, static_cast<std::size_t>(x * 2))
                              : rd32({src, static_cast<std::size_t>(stride)}, static_cast<std::size_t>(x * 4));
                dst[0] = b.get(px);
                dst[1] = g.get(px);
                dst[2] = r.get(px);
                dst[3] = a.mask ? a.get(px) : 255;
                if (dst[3])
                    anyAlpha = true;
            }
        }
    }
    // 32-bit sources whose alpha channel is entirely zero are opaque images with an unused X byte.
    // (A fully transparent image is indistinguishable and useless on a clipboard either way.)
    (void)explicitAlpha;
    if (bpp == 32 && a.mask && !anyAlpha)
        for (std::size_t i = 3; i < img.bgra.size(); i += 4)
            img.bgra[i] = 255;
    return img;
}

Result<std::vector<std::uint8_t>> bgraToDib(const BgraImage& image, std::size_t capBytes) {
    const std::uint64_t w = image.width, h = image.height;
    if (w == 0 || h == 0 || w > 32767 || h > 32767 || image.bgra.size() != w * h * 4)
        return fail(ErrorCode::InvalidArgument, "invalid image");
    const std::uint64_t total = 40 + w * h * 4;
    if (total > capBytes || total > 0xFFFFFFFFull)
        return fail(ErrorCode::ResourceExhausted, "image exceeds clipboard cap");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(total), 0);
    wr32(out, 0, 40);
    wr32(out, 4, static_cast<std::uint32_t>(w));
    wr32(out, 8, static_cast<std::uint32_t>(h));  // positive: bottom-up
    out[12] = 1;                                  // planes
    out[14] = 32;                                 // bit count
    wr32(out, 16, 0);                             // BI_RGB
    wr32(out, 20, static_cast<std::uint32_t>(w * h * 4));
    wr32(out, 24, 3780);  // 96 dpi
    wr32(out, 28, 3780);
    for (std::uint64_t y = 0; y < h; ++y)
        std::memcpy(out.data() + 40 + (h - 1 - y) * w * 4, image.bgra.data() + y * w * 4,
                    static_cast<std::size_t>(w * 4));
    return out;
}

}  // namespace remotewm::rdp
