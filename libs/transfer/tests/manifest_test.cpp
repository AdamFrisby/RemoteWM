#include "remotewm/transfer/manifest.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <cstring>
#include <filesystem>

#include "test_util.h"

using namespace remotewm;
using namespace remotewm::transfer;
using namespace remotewm::transfer::test;

TEST(Sha256, NistVectors) {
    auto hex = [](std::string_view s) {
        return toHex(Sha256::of(std::span(reinterpret_cast<const std::uint8_t*>(s.data()), s.size())));
    };
    EXPECT_EQ(hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    // One million 'a', fed in odd-sized pieces.
    Sha256 s;
    const std::string chunk(997, 'a');
    std::size_t left = 1000000;
    while (left) {
        const std::size_t n = std::min(left, chunk.size());
        s.update(chunk.data(), n);
        left -= n;
    }
    EXPECT_EQ(toHex(s.finish()), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(TransferIdTest, ParseAndFormat) {
    const TransferId a = TransferId::random();
    EXPECT_FALSE(a.isNull());
    EXPECT_EQ(a.str().size(), 32u);
    EXPECT_EQ(TransferId::parse(a.str()), a);
    EXPECT_FALSE(TransferId::parse("../../etc/passwd/xxxxxxxxxxxxxxxxx"));
    EXPECT_FALSE(TransferId::parse("0123456789ABCDEF0123456789abcdef"));  // upper case
    EXPECT_FALSE(TransferId::parse(std::string(32, '0')));                // null id
    EXPECT_FALSE(TransferId::parse("0123"));
    EXPECT_NE(TransferId::random(), TransferId::random());
}

TEST(Utf16, Units) {
    EXPECT_EQ(utf16Units("abc"), 3u);
    EXPECT_EQ(utf16Units("\xC3\xA9"), 1u);          // é
    EXPECT_EQ(utf16Units("\xF0\x9F\x98\x80"), 2u);  // emoji: surrogate pair
    EXPECT_FALSE(utf16Units("\xC0\xAF"));           // overlong '/'
    EXPECT_FALSE(utf16Units("\xED\xA0\x80"));       // surrogate
    EXPECT_FALSE(utf16Units("\xFF"));
}

namespace {
Manifest make(std::initializer_list<std::pair<const char*, bool>> items) {
    Manifest m;
    std::uint32_t id = 1;
    for (auto [p, dir] : items)
        m.entries.push_back(Entry{id++, p, dir ? EntryKind::Directory : EntryKind::File, dir ? 0u : 10u, 0});
    return m;
}
}  // namespace

TEST(Validate, AcceptsWellFormed) {
    EXPECT_TRUE(validateManifest(make({{"a.txt", false}, {"d", true}, {"d/e", true}, {"d/e/f.bin", false}})));
    EXPECT_TRUE(validateManifest(Manifest{}));
}

TEST(Validate, RejectsTraversalAndMalformedPaths) {
    for (const char* bad : {"..", ".", "../x", "a/../../x", "/etc/passwd", "a//b", "a/", "", "d/./x"}) {
        Manifest m = make({{"d", true}, {"a", true}});
        m.entries.push_back(Entry{99, bad, EntryKind::File, 1, 0});
        auto s = validateManifest(m);
        EXPECT_FALSE(s) << bad;
    }
    Manifest nul = make({{"a", false}});
    nul.entries[0].path = std::string("a\0b", 3);
    EXPECT_FALSE(validateManifest(nul));
    Manifest badUtf8 = make({{"a\xC0\xAF", false}});
    EXPECT_EQ(validateManifest(badUtf8).error().code, ErrorCode::ProtocolError);
}

TEST(Validate, RejectsDuplicatesOrphansAndBadIds) {
    EXPECT_FALSE(validateManifest(make({{"a", false}, {"a", false}})));
    EXPECT_FALSE(validateManifest(make({{"d/x", false}})));                // parent not listed
    EXPECT_FALSE(validateManifest(make({{"d/x", false}, {"d", true}})));   // parent listed after
    EXPECT_FALSE(validateManifest(make({{"d", false}, {"d/x", false}})));  // parent is a file
    Manifest ids = make({{"a", false}, {"b", false}});
    ids.entries[1].id = 1;
    EXPECT_FALSE(validateManifest(ids));
    ids.entries[1].id = 0;
    EXPECT_FALSE(validateManifest(ids));
    Manifest dirSize = make({{"d", true}});
    dirSize.entries[0].size = 5;
    EXPECT_FALSE(validateManifest(dirSize));
}

TEST(Validate, Limits) {
    Limits l;
    l.maxEntries = 3;
    EXPECT_EQ(validateManifest(make({{"a", false}, {"b", false}, {"c", false}, {"d", false}}), l).error().code,
              ErrorCode::ResourceExhausted);
    l = Limits{};
    l.maxDepth = 2;
    EXPECT_EQ(validateManifest(make({{"a", true}, {"a/b", true}, {"a/b/c", false}}), l).error().code,
              ErrorCode::ResourceExhausted);
    l = Limits{};
    Manifest longName = make({{"x", false}});
    longName.entries[0].path = std::string(256, 'n');
    EXPECT_EQ(validateManifest(longName, l).error().code, ErrorCode::ResourceExhausted);
    longName.entries[0].path.clear();
    for (int i = 0; i < 128; ++i)
        longName.entries[0].path += "\xF0\x9F\x98\x80";  // 256 UTF-16 units, 128 code points
    EXPECT_FALSE(validateManifest(longName, l));
    Manifest big = make({{"a", false}, {"b", false}});
    big.entries[0].size = (20ull << 30);
    big.entries[1].size = 1;
    EXPECT_EQ(validateManifest(big).error().code, ErrorCode::ResourceExhausted);
    big.entries[0].size = UINT64_MAX;  // overflow attempt
    big.entries[1].size = 2;
    EXPECT_FALSE(validateManifest(big));
}

TEST(Build, RecursiveTreeSymlinksAndSpecialFilesSkipped) {
    ScratchDir dir;
    writeFile(dir / "src/one.txt", randomBytes(10, 1));
    writeFile(dir / "src/tree/two.bin", randomBytes(1000, 2));
    writeFile(dir / "src/tree/sub/three", {});
    std::filesystem::create_symlink("/etc/passwd", dir / "src/tree/link");
    std::filesystem::create_directory_symlink("/etc", dir / "src/tree/dirlink");
    ::mkfifo((dir / "src/tree/fifo").c_str(), 0600);
    std::filesystem::create_symlink(dir / "src/one.txt", dir / "toplink");

    const std::vector<std::string> paths = {dir / "src/one.txt", dir / "src/tree", dir / "toplink"};
    auto built = buildManifest(paths);
    ASSERT_TRUE(built) << built.error().message;
    std::vector<std::string> names;
    for (const auto& e : built->manifest.entries)
        names.push_back(e.path);
    EXPECT_EQ(names, (std::vector<std::string>{"one.txt", "tree", "tree/sub", "tree/sub/three", "tree/two.bin"}));
    EXPECT_EQ(built->manifest.totalBytes(), 1010u);
    EXPECT_EQ(built->localPaths.size(), built->manifest.entries.size());
    EXPECT_EQ(built->localPaths[4], dir / "src/tree/two.bin");
    std::map<std::string, std::string> skipped;
    for (const auto& s : built->skipped)
        skipped[std::filesystem::path(s.path).filename().string()] = s.reason;
    EXPECT_EQ(skipped["link"], "symlink");
    EXPECT_EQ(skipped["dirlink"], "symlink");
    EXPECT_EQ(skipped["fifo"], "special_file");
    EXPECT_EQ(skipped["toplink"], "symlink");
    EXPECT_TRUE(validateManifest(built->manifest));
}

TEST(Build, TopLevelCollisionsAndLimits) {
    ScratchDir dir;
    writeFile(dir / "a/report.txt", {1});
    writeFile(dir / "b/report.txt", {2});
    writeFile(dir / "c/report.txt", {3});
    const std::vector<std::string> paths = {dir / "a/report.txt", dir / "b/report.txt", dir / "c/report.txt"};
    auto built = buildManifest(paths);
    ASSERT_TRUE(built);
    ASSERT_EQ(built->manifest.entries.size(), 3u);
    EXPECT_EQ(built->manifest.entries[1].path, "report (2).txt");
    EXPECT_EQ(built->manifest.entries[2].path, "report (3).txt");

    for (int i = 0; i < 20; ++i)
        writeFile(dir / ("many/f" + std::to_string(i)), {});
    Limits l;
    l.maxEntries = 10;
    const std::vector<std::string> many = {dir / "many"};
    EXPECT_EQ(buildManifest(many, l).error().code, ErrorCode::ResourceExhausted);
    l = Limits{};
    l.maxTotalBytes = 2;
    EXPECT_EQ(buildManifest(paths, l).error().code, ErrorCode::ResourceExhausted);
    const std::vector<std::string> relative = {"relative/path"};
    EXPECT_EQ(buildManifest(relative).error().code, ErrorCode::InvalidArgument);
}
