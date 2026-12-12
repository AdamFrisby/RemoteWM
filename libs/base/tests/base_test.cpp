#include <gtest/gtest.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "remotewm/base/clipboard_html.h"
#include "remotewm/base/host_announcement.h"
#include "remotewm/base/ids.h"
#include "remotewm/base/legacy_paths.h"
#include "remotewm/base/log.h"
#include "remotewm/base/result.h"

TEST(ClipboardHtml, WindowsEnvelopeUsesByteOffsetsAndEnforcesLimits) {
    constexpr auto limit = 1024u;
    const std::string fragment = "<b>café</b>";
    auto native = remotewm::clipboard::htmlToClipboardHtmlFormat(fragment, limit);
    ASSERT_TRUE(native);
    const auto plain = remotewm::clipboard::clipboardHtmlFormatToHtml(*native, limit);
    ASSERT_TRUE(plain);
    EXPECT_EQ(*plain, fragment);
    EXPECT_FALSE(remotewm::clipboard::htmlToClipboardHtmlFormat(fragment, native->size() - 1));
    EXPECT_FALSE(remotewm::clipboard::clipboardHtmlFormatToHtml(*native, native->size() - 1));
    native->resize(50);
    EXPECT_FALSE(remotewm::clipboard::clipboardHtmlFormatToHtml(*native, limit));
}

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
void touch(const std::filesystem::path& p, const std::string& text) {
    std::ofstream(p) << text;
}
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

#ifndef _WIN32
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <unistd.h>

#include "remotewm/base/posix.h"

namespace {
bool cloexec(int fd) {
    return (::fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0;
}
bool nonblocking(int fd) {
    return (::fcntl(fd, F_GETFL) & O_NONBLOCK) != 0;
}
bool readable(int fd, int ms) {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, ms) == 1;
}

// One battery for both the native (Linux) and the portable (macOS etc.) implementations.
template <typename Api>
void exercise() {
    const int s = Api::socket(AF_INET, SOCK_STREAM, 0, 0);
    ASSERT_GE(s, 0);
    EXPECT_TRUE(cloexec(s));
    EXPECT_FALSE(nonblocking(s));
    const int nb = Api::socket(AF_INET, SOCK_DGRAM, 0, remotewm::posix::kNonblock);
    ASSERT_GE(nb, 0);
    EXPECT_TRUE(cloexec(nb));
    EXPECT_TRUE(nonblocking(nb));

    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    ASSERT_EQ(::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
    ASSERT_EQ(::listen(s, 1), 0);
    ASSERT_EQ(::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len), 0);
    const int c = Api::socket(AF_INET, SOCK_STREAM, 0, 0);
    ASSERT_EQ(::connect(c, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
    const int acc = Api::accept(s, nullptr, nullptr, remotewm::posix::kNonblock);
    ASSERT_GE(acc, 0);
    EXPECT_TRUE(cloexec(acc));
    EXPECT_TRUE(nonblocking(acc));
    ::close(c);
    // The peer is gone: a send must fail with EPIPE / ECONNRESET, never kill the process with SIGPIPE.
    char byte = 'x';
    for (int i = 0; i < 4 && ::send(acc, &byte, 1, remotewm::posix::kSendNoSignal) >= 0; ++i)
        ::usleep(20000);
    SUCCEED();

    int sv[2];
    ASSERT_EQ(Api::socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    EXPECT_TRUE(cloexec(sv[0]) && cloexec(sv[1]));
    int fds[2];
    ASSERT_EQ(Api::pipe(fds, 0), 0);
    EXPECT_TRUE(cloexec(fds[0]) && cloexec(fds[1]));
    EXPECT_FALSE(nonblocking(fds[0]));

    unsigned char r1[32] = {}, r2[32] = {};
    ASSERT_TRUE(Api::randomBytes(r1, sizeof r1));
    ASSERT_TRUE(Api::randomBytes(r2, sizeof r2));
    EXPECT_NE(std::string(reinterpret_cast<char*>(r1), sizeof r1), std::string(reinterpret_cast<char*>(r2), sizeof r2));

    remotewm::posix::WakeFd w;
    ASSERT_TRUE(Api::openWake(w));
    EXPECT_TRUE(cloexec(w.readFd));
    EXPECT_FALSE(readable(w.readFd, 0));
    for (int i = 0; i < 3; ++i)
        Api::signalWake(w);
    EXPECT_TRUE(readable(w.readFd, 1000));
    Api::drainWake(w);
    EXPECT_FALSE(readable(w.readFd, 0));
    remotewm::posix::closeWake(w);
    EXPECT_FALSE(w.valid());

    for (int fd : {s, nb, acc, sv[0], sv[1], fds[0], fds[1]})
        ::close(fd);
}

struct Native {
    static int socket(int d, int t, int p, int f) { return remotewm::posix::socket(d, t, p, f); }
    static int accept(int l, sockaddr* a, socklen_t* n, int f) { return remotewm::posix::accept(l, a, n, f); }
    static int socketpair(int d, int t, int p, int sv[2]) { return remotewm::posix::socketpair(d, t, p, sv); }
    static int pipe(int fds[2], int f) { return remotewm::posix::pipe(fds, f); }
    static bool randomBytes(void* b, std::size_t n) { return remotewm::posix::randomBytes(b, n); }
    static bool openWake(remotewm::posix::WakeFd& w) { return remotewm::posix::openWake(w); }
    static void signalWake(const remotewm::posix::WakeFd& w) { remotewm::posix::signalWake(w); }
    static void drainWake(const remotewm::posix::WakeFd& w) { remotewm::posix::drainWake(w); }
};
struct Portable {
    static int socket(int d, int t, int p, int f) { return remotewm::posix::portable::socket(d, t, p, f); }
    static int accept(int l, sockaddr* a, socklen_t* n, int f) { return remotewm::posix::portable::accept(l, a, n, f); }
    static int socketpair(int d, int t, int p, int sv[2]) { return remotewm::posix::portable::socketpair(d, t, p, sv); }
    static int pipe(int fds[2], int f) { return remotewm::posix::portable::pipe(fds, f); }
    static bool randomBytes(void* b, std::size_t n) { return remotewm::posix::portable::randomBytes(b, n); }
    static bool openWake(remotewm::posix::WakeFd& w) { return remotewm::posix::portable::openWake(w); }
    static void signalWake(const remotewm::posix::WakeFd& w) { remotewm::posix::portable::signalWake(w); }
    static void drainWake(const remotewm::posix::WakeFd& w) { remotewm::posix::portable::drainWake(w); }
};
}  // namespace

TEST(Posix, NativeHelpers) {
    exercise<Native>();
}
TEST(Posix, PortableFallbacksUsedOnMacOS) {
    ::signal(SIGPIPE, SIG_DFL);  // the portable path must not depend on SIGPIPE being ignored
    exercise<Portable>();
}
#endif

TEST(HostAnnouncement, PortOnlyAndStrictFraming) {
    using namespace remotewm::discovery;
    EXPECT_EQ(advertisedPort(announcement(47810)), 47810);
    EXPECT_EQ(advertisedPort(announcement(65535)), 65535);
    for (auto bad : {"", "RemoteWM/1 0", "RemoteWM/1 65536", "RemoteWM/1 -1", "RemoteWM/1 22\n",
                     "RemoteWM/2 47810", "RemoteWM/1 80 127.0.0.1", "RemoteWM/1 00001"})
        EXPECT_FALSE(advertisedPort(bad));
}
