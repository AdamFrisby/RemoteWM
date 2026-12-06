#include "remotewm/rdp/file_clip.h"

#include <algorithm>
#include <cstring>

namespace remotewm::rdp {

namespace {
constexpr std::uint32_t kFdAttributes = 0x00000004, kFdWritesTime = 0x00000020, kFdFileSize = 0x00000040,
                        kFdProgressUi = 0x00004000, kFdUnicode = 0x80000000u;
constexpr std::uint32_t kAttrDirectory = 0x10, kAttrNormal = 0x80;
constexpr std::uint64_t kEpochDiff100ns = 116444736000000000ull;  // 1601-01-01 -> 1970-01-01 in 100 ns ticks

void put32(std::uint8_t* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
std::uint32_t get32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}

// UTF-8 -> UTF-16 (strict).
std::optional<std::u16string> toUtf16(std::string_view s) {
    std::u16string out;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        char32_t cp = 0;
        std::size_t n = 0;
        if (c < 0x80) {
            cp = c;
            n = 1;
        } else if ((c & 0xe0) == 0xc0) {
            cp = c & 0x1f;
            n = 2;
        } else if ((c & 0xf0) == 0xe0) {
            cp = c & 0x0f;
            n = 3;
        } else if ((c & 0xf8) == 0xf0) {
            cp = c & 0x07;
            n = 4;
        } else
            return std::nullopt;
        if (i + n > s.size())
            return std::nullopt;
        for (std::size_t k = 1; k < n; ++k) {
            const auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xc0) != 0x80)
                return std::nullopt;
            cp = (cp << 6) | (cc & 0x3f);
        }
        if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10ffff)) ||
            (cp >= 0xd800 && cp <= 0xdfff))
            return std::nullopt;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xd800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xdc00 + (cp & 0x3ff)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
        i += n;
    }
    return out;
}

std::optional<std::string> toUtf8(std::u16string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        char32_t cp = s[i];
        if (cp >= 0xd800 && cp <= 0xdbff) {
            if (i + 1 >= s.size() || s[i + 1] < 0xdc00 || s[i + 1] > 0xdfff)
                return std::nullopt;
            cp = 0x10000 + ((cp - 0xd800) << 10) + (s[i + 1] - 0xdc00);
            ++i;
        } else if (cp >= 0xdc00 && cp <= 0xdfff) {
            return std::nullopt;
        }
        if (cp < 0x80)
            out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        }
    }
    return out;
}

bool validRelative(std::string_view p) {
    if (p.empty() || p.front() == '/' || p.back() == '/')
        return false;
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = p.find('/', start);
        const std::string_view comp =
            p.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (comp.empty() || comp == "." || comp == "..")
            return false;
        if (comp.size() >= 2 && comp[1] == ':')
            return false;  // drive letter
        for (unsigned char ch : comp)
            if (ch < 0x20 || ch == 0x7f)
                return false;
        if (end == std::string_view::npos)
            break;
        start = end + 1;
    }
    return true;
}
}  // namespace

std::uint64_t unixNsToFileTime(std::int64_t ns) noexcept {
    if (ns <= 0)
        return 0;
    return static_cast<std::uint64_t>(ns / 100) + kEpochDiff100ns;
}
std::int64_t fileTimeToUnixNs(std::uint64_t ft) noexcept {
    if (ft <= kEpochDiff100ns)
        return 0;
    const std::uint64_t ticks = ft - kEpochDiff100ns;
    if (ticks > static_cast<std::uint64_t>(INT64_MAX / 100))
        return 0;
    return static_cast<std::int64_t>(ticks) * 100;
}

Result<std::vector<std::uint8_t>> encodeFileGroupDescriptor(std::span<const ClipFileEntry> entries) {
    if (entries.size() > kMaxClipFiles)
        return fail(ErrorCode::ResourceExhausted, "too many files");
    std::vector<std::uint8_t> out(4 + entries.size() * kFileDescriptorBytes, 0);
    put32(out.data(), static_cast<std::uint32_t>(entries.size()));
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (!validRelative(e.path))
            return fail(ErrorCode::InvalidArgument, "bad path");
        auto name = toUtf16(e.path);
        if (!name)
            return fail(ErrorCode::InvalidArgument, "path is not UTF-8");
        if (name->size() > kMaxClipPathUnits)
            return fail(ErrorCode::ResourceExhausted, "path_too_long");
        for (auto& ch : *name)
            if (ch == u'/')
                ch = u'\\';
        std::uint8_t* d = out.data() + 4 + i * kFileDescriptorBytes;
        std::uint32_t flags = kFdAttributes | kFdProgressUi | kFdUnicode;
        if (!e.directory)
            flags |= kFdFileSize;
        const std::uint64_t ft = unixNsToFileTime(e.mtimeNs);
        if (ft)
            flags |= kFdWritesTime;
        put32(d + 0, flags);  // dwFlags
        // clsid (16), sizel (8), pointl (8): zero
        put32(d + 36, e.directory ? kAttrDirectory : kAttrNormal);  // dwFileAttributes
        // ftCreationTime (8) @40, ftLastAccessTime (8) @48, ftLastWriteTime (8) @56
        put32(d + 56, static_cast<std::uint32_t>(ft));
        put32(d + 60, static_cast<std::uint32_t>(ft >> 32));
        const std::uint64_t size = e.directory ? 0 : e.size;
        put32(d + 64, static_cast<std::uint32_t>(size >> 32));  // nFileSizeHigh
        put32(d + 68, static_cast<std::uint32_t>(size));        // nFileSizeLow
        for (std::size_t k = 0; k < name->size(); ++k) {        // cFileName[260] @72, NUL-terminated
            d[72 + 2 * k] = static_cast<std::uint8_t>((*name)[k]);
            d[73 + 2 * k] = static_cast<std::uint8_t>((*name)[k] >> 8);
        }
    }
    return out;
}

Result<std::vector<ClipFileEntry>> decodeFileGroupDescriptor(std::span<const std::uint8_t> data,
                                                             std::uint32_t maxEntries) {
    if (data.size() < 4)
        return fail(ErrorCode::ProtocolError, "file list too short");
    const std::uint32_t count = get32(data.data());
    if (count > maxEntries)
        return fail(ErrorCode::ResourceExhausted, "too many files");
    if ((data.size() - 4) / kFileDescriptorBytes < count)
        return fail(ErrorCode::ProtocolError, "file list truncated");
    std::vector<ClipFileEntry> out;
    out.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* d = data.data() + 4 + static_cast<std::size_t>(i) * kFileDescriptorBytes;
        const std::uint32_t flags = get32(d);
        ClipFileEntry e;
        e.directory = (flags & kFdAttributes) && (get32(d + 36) & kAttrDirectory);
        if ((flags & kFdFileSize) && !e.directory)
            e.size = (static_cast<std::uint64_t>(get32(d + 64)) << 32) | get32(d + 68);
        if (flags & kFdWritesTime)
            e.mtimeNs = fileTimeToUnixNs((static_cast<std::uint64_t>(get32(d + 60)) << 32) | get32(d + 56));
        std::u16string name;
        bool terminated = false;
        for (std::size_t k = 0; k < 260; ++k) {
            const char16_t ch = static_cast<char16_t>(d[72 + 2 * k] | (d[73 + 2 * k] << 8));
            if (ch == 0) {
                terminated = true;
                break;
            }
            name.push_back(ch == u'\\' ? u'/' : ch);
        }
        if (!terminated || name.empty())
            return fail(ErrorCode::ProtocolError, "bad file name");
        auto utf8 = toUtf8(name);
        if (!utf8 || !validRelative(*utf8))
            return fail(ErrorCode::ProtocolError, "bad file name");
        e.path = std::move(*utf8);
        out.push_back(std::move(e));
    }
    return out;
}

std::optional<ClampedRange> clampFileRange(std::uint64_t size, std::uint64_t offset, std::uint32_t requested,
                                           std::uint32_t maxChunk) noexcept {
    if (offset > size)
        return std::nullopt;
    const std::uint64_t left = size - offset;
    return ClampedRange{offset, static_cast<std::uint32_t>(std::min<std::uint64_t>({left, requested, maxChunk}))};
}

FileServeTracker::FileServeTracker(std::vector<std::uint64_t> sizes, std::vector<bool> directories)
    : sizes_(std::move(sizes)), touched_(sizes_.size(), false) {
    for (std::size_t i = 0; i < directories.size() && i < touched_.size(); ++i)
        if (directories[i]) {
            touched_[i] = true;
            ++touchedCount_;
        }
}

bool FileServeTracker::sized(std::uint32_t index) {
    if (index >= sizes_.size() || touched_[index] || sizes_[index] != 0)
        return false;
    touched_[index] = true;
    ++touchedCount_;
    return true;
}

bool FileServeTracker::served(std::uint32_t index, std::uint64_t offset, std::uint32_t length) {
    ++reads_;
    bytes_ += length;
    if (index >= sizes_.size() || touched_[index] || offset + length < sizes_[index])
        return false;
    touched_[index] = true;
    ++touchedCount_;
    return true;
}

}  // namespace remotewm::rdp
