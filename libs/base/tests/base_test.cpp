#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "remotewm/base/ids.h"
#include "remotewm/base/legacy_paths.h"
#include "remotewm/base/log.h"
#include "remotewm/base/result.h"

TEST(Uuid, RoundTrip) {
    const auto id = remotewm::EndpointId::generate();
    EXPECT_FALSE(id.isNil());
    const auto parsed = remotewm::EndpointId::parse(id.toString());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, id);
    EXPECT_EQ(remotewm::Uuid::fromBytes(id.value.toBytes()), id.value);
    EXPECT_FALSE(remotewm::Uuid::parse("not-a-uuid").has_value());
}

TEST(Result, Fail) {
    remotewm::Result<int> r = remotewm::fail(remotewm::ErrorCode::Unsupported, "nope");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, remotewm::ErrorCode::Unsupported);
}

TEST(Log, StructuredAndEscaped) {
    std::string captured;
    remotewm::log::setSink([&](auto, auto, auto, const std::string& line) { captured = line; });
    remotewm::log::info("test", "thing.happened", {{"k", "a\"b"}, {"n", 3}});
    remotewm::log::setSink({});
    EXPECT_NE(captured.find("\"event\":\"thing.happened\""), std::string::npos);
    EXPECT_NE(captured.find("a\\\"b"), std::string::npos);
    EXPECT_NE(captured.find("\"n\":\"3\""), std::string::npos);
}

namespace {
struct TempDir {
    std::filesystem::path path;
    TempDir() {
        path = std::filesystem::temp_directory_path() / ("remotewm-base-" + remotewm::Uuid::generate().toString());
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
void touch(const std::filesystem::path& p, const std::string& text) { std::ofstream(p) << text; }
std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
}  // namespace

TEST(LegacyPaths, MovesOldDirectoryOnce) {
    TempDir t;
    const auto legacy = t.path / "share" / "rws", current = t.path / "share" / "remotewm";
    std::filesystem::create_directories(legacy);
    touch(legacy / "vault.bin", "v");
    EXPECT_EQ(remotewm::migrateLegacyPath(legacy, current).outcome, remotewm::LegacyMove::Moved);
    EXPECT_FALSE(std::filesystem::exists(legacy));
    EXPECT_EQ(slurp(current / "vault.bin"), "v");
    EXPECT_EQ(remotewm::migrateLegacyPath(legacy, current).outcome, remotewm::LegacyMove::NothingToDo);
}

TEST(LegacyPaths, NeverOverwritesTheNewLocation) {
    TempDir t;
    std::filesystem::create_directories(t.path / "old");
    std::filesystem::create_directories(t.path / "new");
    touch(t.path / "old" / "a", "old");
    touch(t.path / "new" / "a", "new");
    EXPECT_EQ(remotewm::migrateLegacyPath(t.path / "old", t.path / "new").outcome, remotewm::LegacyMove::KeptBoth);
    EXPECT_EQ(slurp(t.path / "new" / "a"), "new");
    EXPECT_EQ(slurp(t.path / "old" / "a"), "old");
}

TEST(LegacyPaths, DatabaseMovesWithItsWal) {
    TempDir t;
    touch(t.path / "rws.sqlite", "db");
    touch(t.path / "rws.sqlite-wal", "wal");
    EXPECT_EQ(remotewm::migrateLegacyDatabase(t.path / "rws.sqlite", t.path / "remotewm.sqlite").outcome,
              remotewm::LegacyMove::Moved);
    EXPECT_EQ(slurp(t.path / "remotewm.sqlite"), "db");
    EXPECT_EQ(slurp(t.path / "remotewm.sqlite-wal"), "wal");
    EXPECT_FALSE(std::filesystem::exists(t.path / "rws.sqlite-wal"));
}
