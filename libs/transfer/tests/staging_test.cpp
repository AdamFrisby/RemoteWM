#include "remotewm/transfer/staging.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <utime.h>

#include <filesystem>

#include "test_util.h"

using namespace remotewm;
using namespace remotewm::transfer;
using namespace remotewm::transfer::test;
namespace fs = std::filesystem;

namespace {
mode_t modeOf(const std::string& p) {
    struct stat st{};
    ::lstat(p.c_str(), &st);
    return st.st_mode & 07777;
}
Status writeAll(int fd, std::string_view s) {
    if (::write(fd, s.data(), s.size()) != static_cast<ssize_t>(s.size()))
        return fail(ErrorCode::IoError, "write");
    return {};
}
}  // namespace

TEST(Staging, RootIsPrivateAndCreatedWithParents) {
    ScratchDir dir;
    auto root = StagingRoot::open(dir / "cache/remotewm-host/drops");
    ASSERT_TRUE(root) << root.error().message;
    EXPECT_EQ(modeOf(dir / "cache/remotewm-host/drops"), 0700u);
    EXPECT_EQ(modeOf(dir / "cache/remotewm-host"), 0700u);
    // A root that is accessible to others is tightened.
    ::chmod((dir / "cache/remotewm-host/drops").c_str(), 0755);
    ASSERT_TRUE(StagingRoot::open(dir / "cache/remotewm-host/drops"));
    EXPECT_EQ(modeOf(dir / "cache/remotewm-host/drops"), 0700u);
    // A root that is a symlink is refused.
    fs::create_directory_symlink(dir / "cache", dir / "linkroot");
    EXPECT_FALSE(StagingRoot::open(dir / "linkroot"));
    EXPECT_FALSE(StagingRoot::open("relative"));
}

TEST(Staging, TransferLayoutFinalizeClearsExecBitsAndNeverReplaces) {
    ScratchDir dir;
    auto root = *StagingRoot::open(dir / "drops");
    const TransferId id = TransferId::random();
    auto t = root->create(id);
    ASSERT_TRUE(t);
    EXPECT_EQ(modeOf(dir / ("drops/" + id.str())), 0700u);
    EXPECT_FALSE(root->create(id));  // already exists
    ASSERT_TRUE((*t)->makeDirectory("a/b"));
    auto fd = (*t)->openPartial(5, true);
    ASSERT_TRUE(fd);
    ::fchmod(fd->get(), 0777);
    ASSERT_TRUE(writeAll(fd->get(), "hello"));
    ASSERT_TRUE((*t)->finalize(5, "a/b/x.sh", 1600000000000000000));
    const std::string final = (*t)->absolute("a/b/x.sh");
    EXPECT_EQ(readFile(final), (std::vector<std::uint8_t>{'h', 'e', 'l', 'l', 'o'}));
    EXPECT_EQ(modeOf(final) & 0111, 0u);
    struct stat st{};
    ::stat(final.c_str(), &st);
    EXPECT_EQ(st.st_mtime, 1600000000);
    EXPECT_FALSE(fs::exists(dir / ("drops/" + id.str() + "/.partial/5")));
    // Same name again: refused, existing content kept.
    auto fd2 = (*t)->openPartial(6, true);
    ASSERT_TRUE(writeAll(fd2->get(), "evil"));
    EXPECT_FALSE((*t)->finalize(6, "a/b/x.sh", 0));
    EXPECT_EQ(readFile(final).size(), 5u);
    EXPECT_FALSE((*t)->complete());
    ASSERT_TRUE((*t)->markComplete());
    EXPECT_TRUE((*t)->complete());
}

TEST(Staging, UnsafeComponentsAndPlantedSymlinksCannotEscape) {
    ScratchDir dir;
    fs::create_directories(dir / "outside");
    auto root = *StagingRoot::open(dir / "drops");
    const TransferId id = TransferId::random();
    auto t = *root->create(id);
    for (const char* bad : {"../x", "a/../../x", "/abs", "", "a//b", ".", "a/./b"})
        EXPECT_FALSE(t->makeDirectory(bad)) << bad;
    // Someone plants a symlink inside files/ pointing outside: writes through it are refused.
    fs::create_directory_symlink(dir / "outside", t->filesPath() + "/evil");
    EXPECT_FALSE(t->makeDirectory("evil/sub"));
    auto fd = t->openPartial(1, true);
    ASSERT_TRUE(fd);
    EXPECT_FALSE(t->finalize(1, "evil/file", 0));
    EXPECT_TRUE(fs::is_empty(dir / "outside"));
    // A symlink as the final name is not replaced and not followed.
    fs::create_symlink(dir / "outside/target", t->filesPath() + "/name");
    EXPECT_FALSE(t->finalize(1, "name", 0));
    EXPECT_FALSE(fs::exists(dir / "outside/target"));
    EXPECT_FALSE(t->openFinal("name"));
    // The partial name itself cannot be a planted link either.
    fs::create_symlink(dir / "outside/p", t->path() + "/.partial/9");
    EXPECT_FALSE(t->openPartial(9, true));
    EXPECT_FALSE(t->openPartial(9, false));
    EXPECT_FALSE(fs::exists(dir / "outside/p"));
}

TEST(Staging, RemoveAndCleanupNeverFollowLinks) {
    ScratchDir dir;
    writeFile(dir / "outside/keep.txt", {1, 2, 3});
    auto root = *StagingRoot::open(dir / "drops");
    const TransferId oldId = TransferId::random(), newId = TransferId::random(), keptId = TransferId::random();
    auto o = *root->create(oldId);
    ASSERT_TRUE(o->makeDirectory("d"));
    fs::create_directory_symlink(dir / "outside", o->filesPath() + "/d/link");
    ASSERT_TRUE(root->create(newId));
    ASSERT_TRUE(root->create(keptId));
    writeFile(dir / "drops/not-a-transfer", {1});
    const auto past = std::time(nullptr) - 3 * 86400;
    for (const auto& id : {oldId, keptId}) {
        const std::string p = dir / ("drops/" + id.str());
        struct utimbuf tb{past, past};
        ::utime(p.c_str(), &tb);
    }
    EXPECT_EQ(root->cleanup(std::chrono::hours(24), {keptId}), 1u);
    EXPECT_FALSE(root->exists(oldId));
    EXPECT_TRUE(root->exists(newId));
    EXPECT_TRUE(root->exists(keptId));
    EXPECT_TRUE(fs::exists(dir / "drops/not-a-transfer"));
    EXPECT_EQ(readFile(dir / "outside/keep.txt").size(), 3u);
    EXPECT_TRUE(root->remove(newId));
    EXPECT_TRUE(root->remove(newId));  // already gone: fine
    // A transfer "directory" that is a planted symlink: only the link goes.
    const TransferId planted = TransferId::random();
    fs::create_directory_symlink(dir / "outside", dir / ("drops/" + planted.str()));
    EXPECT_TRUE(root->remove(planted));
    EXPECT_EQ(readFile(dir / "outside/keep.txt").size(), 3u);
}
