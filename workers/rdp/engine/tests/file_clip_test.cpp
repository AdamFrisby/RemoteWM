// RDP clipboard files (ADR 0012): FileGroupDescriptorW encoding / strict decoding, FILETIME, range clamping
// and served-read accounting.
#include "remotewm/rdp/file_clip.h"

#include <gtest/gtest.h>

using namespace remotewm;
using namespace remotewm::rdp;

namespace {
std::uint32_t le32(const std::vector<std::uint8_t>& b, std::size_t at) {
    return b[at] | b[at + 1] << 8 | b[at + 2] << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24;
}
// Writes a UTF-16 name into descriptor `i` of an encoded list.
void setName(std::vector<std::uint8_t>& b, std::size_t i, const std::u16string& name) {
    std::uint8_t* d = b.data() + 4 + i * kFileDescriptorBytes;
    std::fill(d + 72, d + 72 + 520, 0);
    for (std::size_t k = 0; k < name.size(); ++k) {
        d[72 + 2 * k] = static_cast<std::uint8_t>(name[k]);
        d[73 + 2 * k] = static_cast<std::uint8_t>(name[k] >> 8);
    }
}
}  // namespace

TEST(FileClip, EncodesTheWindowsLayoutAndRoundTrips) {
    const std::vector<ClipFileEntry> in = {
        {"photos", true, 0, 0},
        {"photos/b\u00e9b\u00e9 \U0001F600.jpg", false, 5'000'000'000ull, 1'700'000'000'123'456'700},
        {"report.docx", false, 70000, 0},
    };
    auto enc = encodeFileGroupDescriptor(in);
    ASSERT_TRUE(enc) << enc.error().message;
    ASSERT_EQ(enc->size(), 4 + 3 * kFileDescriptorBytes);
    EXPECT_EQ(le32(*enc, 0), 3u);
    // Directory: FILE_ATTRIBUTE_DIRECTORY, no FD_FILESIZE; flags carry FD_UNICODE and the progress UI.
    EXPECT_EQ(le32(*enc, 4 + 36), 0x10u);
    EXPECT_EQ(le32(*enc, 4) & 0x40u, 0u);
    EXPECT_NE(le32(*enc, 4) & 0x80000000u, 0u);
    EXPECT_NE(le32(*enc, 4) & 0x4000u, 0u);
    // A > 4 GiB file: high / low size words, backslash separator on the wire.
    const std::size_t d1 = 4 + kFileDescriptorBytes;
    EXPECT_EQ(le32(*enc, d1 + 64), 1u);
    EXPECT_EQ(le32(*enc, d1 + 68), static_cast<std::uint32_t>(5'000'000'000ull));
    EXPECT_EQ((*enc)[d1 + 72 + 12], '\\');  // "photos\..."
    auto dec = decodeFileGroupDescriptor(*enc);
    ASSERT_TRUE(dec) << dec.error().message;
    ASSERT_EQ(dec->size(), 3u);
    EXPECT_EQ((*dec)[0], in[0]);
    EXPECT_EQ((*dec)[1].path, in[1].path);
    EXPECT_EQ((*dec)[1].size, in[1].size);
    EXPECT_EQ((*dec)[1].mtimeNs, 1'700'000'000'123'456'700);  // 100 ns resolution survives
    EXPECT_EQ((*dec)[2], in[2]);
}

TEST(FileClip, RefusesWhatWindowsCannotTake) {
    EXPECT_FALSE(encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{"../etc/passwd", false, 1, 0}}));
    EXPECT_FALSE(encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{"/abs", false, 1, 0}}));
    EXPECT_FALSE(encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{"a//b", false, 1, 0}}));
    EXPECT_FALSE(encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{std::string("bad\xff", 4), false, 1, 0}}));
    auto tooLong = encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{std::string(260, 'x'), false, 1, 0}});
    ASSERT_FALSE(tooLong);
    EXPECT_EQ(tooLong.error().code, ErrorCode::ResourceExhausted);
    EXPECT_TRUE(encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{std::string(259, 'x'), false, 1, 0}}));
    std::vector<ClipFileEntry> many(kMaxClipFiles + 1, ClipFileEntry{"f", false, 0, 0});
    EXPECT_FALSE(encodeFileGroupDescriptor(many));
}

TEST(FileClip, DecoderTreatsTheServerListAsHostile) {
    auto ok = encodeFileGroupDescriptor(std::vector<ClipFileEntry>{{"a.txt", false, 3, 0}, {"b.txt", false, 4, 0}});
    ASSERT_TRUE(ok);
    // Truncated, short, lying count.
    EXPECT_FALSE(decodeFileGroupDescriptor(std::span(ok->data(), 3)));
    EXPECT_FALSE(decodeFileGroupDescriptor(std::span(ok->data(), ok->size() - 1)));
    auto lie = *ok;
    lie[0] = 0xff;
    lie[1] = 0xff;
    EXPECT_FALSE(decodeFileGroupDescriptor(lie));
    EXPECT_EQ(decodeFileGroupDescriptor(*ok, 1).error().code, ErrorCode::ResourceExhausted);
    // Traversal, absolute, drive letters, control characters, empty, unterminated, lone surrogate.
    for (const std::u16string& bad : {std::u16string(u"..\\x"), std::u16string(u"a\\..\\..\\x"), std::u16string(u"\\x"),
                                      std::u16string(u"C:\\Windows\\x"), std::u16string(u"a\nb"), std::u16string(u""),
                                      std::u16string(1, char16_t(0xd800))}) {
        auto b = *ok;
        setName(b, 1, bad);
        EXPECT_FALSE(decodeFileGroupDescriptor(b)) << std::string(bad.begin(), bad.end());
    }
    auto unterminated = *ok;
    std::uint8_t* d = unterminated.data() + 4;
    for (std::size_t k = 0; k < 260; ++k)
        d[72 + 2 * k] = 'x';
    EXPECT_FALSE(decodeFileGroupDescriptor(unterminated));
    // Extra trailing bytes are tolerated (Windows pads); the count rules.
    auto padded = *ok;
    padded.resize(padded.size() + 7, 0);
    EXPECT_TRUE(decodeFileGroupDescriptor(padded));
}

TEST(FileClip, RangesAreClampedToTheDeclaredSize) {
    EXPECT_EQ(clampFileRange(100, 0, 1000)->length, 100u);
    EXPECT_EQ(clampFileRange(100, 90, 1000)->length, 10u);
    EXPECT_EQ(clampFileRange(100, 100, 1000)->length, 0u);  // EOF: empty answer
    EXPECT_FALSE(clampFileRange(100, 101, 1));
    EXPECT_EQ(clampFileRange(1ull << 40, 0, 0xffffffffu)->length, kMaxFileContentsChunk);
    EXPECT_EQ(clampFileRange(1ull << 40, (1ull << 40) - 5, 0xffffffffu)->offset, (1ull << 40) - 5);
}

TEST(FileClip, FileTimeConversion) {
    EXPECT_EQ(unixNsToFileTime(0), 0u);
    EXPECT_EQ(unixNsToFileTime(1'000'000'000), 116444736000000000ull + 10'000'000ull);
    EXPECT_EQ(fileTimeToUnixNs(116444736000000000ull + 10'000'000ull), 1'000'000'000);
    EXPECT_EQ(fileTimeToUnixNs(1), 0);  // before 1970: unknown
    EXPECT_EQ(fileTimeToUnixNs(~0ull), 0);
}

TEST(FileClip, ServeTrackerCountsFilesReadToTheirEnd) {
    FileServeTracker t({10, 0, 0, 5}, {false, false, true, false});
    EXPECT_EQ(t.touched(), 1u);  // the directory
    EXPECT_FALSE(t.served(0, 0, 4));
    EXPECT_TRUE(t.served(0, 4, 6));
    EXPECT_FALSE(t.served(0, 0, 10));  // a re-read does not count twice
    EXPECT_TRUE(t.sized(1));           // empty file: its size was asked
    EXPECT_FALSE(t.sized(3));          // non-empty file: SIZE is not a read
    EXPECT_FALSE(t.allTouched());
    EXPECT_TRUE(t.served(3, 0, 5));
    EXPECT_TRUE(t.allTouched());
    EXPECT_EQ(t.bytes(), 25u);
    EXPECT_EQ(t.reads(), 4u);
    EXPECT_FALSE(t.served(99, 0, 1));  // out of range: counted as a read, never touched
}
