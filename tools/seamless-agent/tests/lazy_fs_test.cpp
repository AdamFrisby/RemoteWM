// The agent's lazy FUSE view (lazy_fs.h) on a REAL mount, fed by a real Sender through an in-process "wire".
// Skips where FUSE cannot be used (no /dev/fuse or fusermount3: typical inside containers); the same tree
// operations are unit-tested without FUSE in libs/transfer (LazyTreeOperations).
#include "lazy_fs.h"

#include <dirent.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <thread>

#include "remotewm/transfer/sender.h"

using namespace remotewm;
using namespace remotewm::agent;
namespace tr = remotewm::transfer;
namespace fs = std::filesystem;

namespace {
std::vector<std::uint8_t> bytes(std::size_t n, unsigned seed) {
    std::mt19937 rng(seed);
    std::vector<std::uint8_t> v(n);
    for (auto& b : v)
        b = static_cast<std::uint8_t>(rng());
    return v;
}
void writeFile(const std::string& p, const std::vector<std::uint8_t>& d) {
    fs::create_directories(fs::path(p).parent_path());
    std::ofstream(p, std::ios::binary)
        .write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));
}
bool mounted(const std::string& path) {
    std::ifstream m("/proc/mounts");
    std::string line;
    while (std::getline(m, line))
        if (line.find(" " + path + " ") != std::string::npos)
            return true;
    return false;
}

struct Rig {
    std::string dir;
    std::shared_ptr<tr::StagingRoot> root;
    std::unique_ptr<tr::Sender> sender;
    std::shared_ptr<tr::Receiver> receiver;
    std::map<std::string, std::vector<std::uint8_t>> content;
    std::atomic<bool> stop{false}, paused{true}, connected{true}, dropWire{false};
    std::thread pump;

    Rig() {
        dir = fs::current_path().string() + "/remotewm-lazyfs-test-" + std::to_string(getpid());
        fs::remove_all(dir);
        content = {{"top.txt", bytes(5000, 1)}, {"big.bin", bytes(3 << 20, 2)}, {"d/inner.dat", bytes(70000, 3)}};
        for (const auto& [rel, d] : content)
            writeFile(dir + "/src/" + rel, d);
        const std::vector<std::string> paths = {dir + "/src/top.txt", dir + "/src/big.bin", dir + "/src/d"};
        auto local = *tr::buildManifest(paths);
        const auto id = tr::TransferId::random();
        sender = std::make_unique<tr::Sender>(id, local.manifest, *tr::FdFileSource::openAll(local));
        root = *tr::StagingRoot::open(dir + "/drops");
        tr::ReceiverOptions ro;
        ro.windowBytes = 256 * 1024;
        receiver = *tr::Receiver::create(sender->offer(), root, ro);
        // Background hydration only runs when not paused; demand reads are always served (that is the point).
        pump = std::thread([this] {
            while (!stop) {
                if (dropWire) {  // the "connection" went away: whatever was in flight is lost
                    parked.clear();
                    sender->reset();
                    dropWire = false;
                }
                if (connected) {
                    for (auto& m : receiver->poll()) {
                        auto* rr = std::get_if<tr::ReadRequest>(&m);
                        if (rr && rr->priority == tr::Priority::Background && paused) {
                            parked.push_back(*rr);
                            continue;
                        }
                        (void)sender->handle(m);
                    }
                    if (!paused) {
                        for (auto& r : parked)
                            (void)sender->handle(r);
                        parked.clear();
                    }
                    while (auto m = sender->next())
                        (void)receiver->handle(*m);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    ~Rig() {
        stop = true;
        pump.join();
        (void)!std::system(("fusermount3 -u -z '" + dir + "/drops' 2>/dev/null").c_str());
        fs::remove_all(dir);
    }
    std::vector<tr::ReadRequest> parked;
};
}  // namespace

TEST(LazyFs, RealMountServesDemandReadsBeforeHydrationThenDetaches) {
    std::string why;
    if (!LazyMount::available(&why))
        GTEST_SKIP() << "FUSE unavailable here: " << why;
    Rig s;
    auto tree = std::make_shared<tr::LazyTree>(s.receiver);
    std::string error;
    auto mount = LazyMount::mount(tree, s.receiver->filesPath(), error);
    if (!mount)
        GTEST_SKIP() << "FUSE mount failed here: " << error;
    const std::string files = s.receiver->filesPath();
    ASSERT_TRUE(mounted(files));

    // Directory listing and attributes come from the manifest; nothing has been transferred yet.
    std::set<std::string> names;
    for (const auto& e : fs::directory_iterator(files))
        names.insert(e.path().filename().string());
    EXPECT_EQ(names, (std::set<std::string>{"top.txt", "big.bin", "d"}));
    EXPECT_EQ(fs::file_size(files + "/big.bin"), 3u << 20);
    struct stat st{};
    ASSERT_EQ(::stat((files + "/top.txt").c_str(), &st), 0);
    // Ordinary user modes (as the staged files get), not 0444 / 0555: a file manager copies the mode bits.
    EXPECT_EQ(st.st_mode & 07777, 0644u);
    ASSERT_EQ(::stat((files + "/d").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, 0755u);
    EXPECT_EQ(s.receiver->progress().bytesReceived, 0u);

    // Read-only.
    EXPECT_LT(::open((files + "/top.txt").c_str(), O_WRONLY), 0);
    EXPECT_LT(::open((files + "/new").c_str(), O_CREAT | O_WRONLY, 0644), 0);
    EXPECT_NE(::mkdir((files + "/x").c_str(), 0755), 0);

    // A read deep inside the big file is served on demand while background hydration is paused.
    const int fd = ::open((files + "/big.bin").c_str(), O_RDONLY);
    ASSERT_GE(fd, 0);
    std::vector<std::uint8_t> buf(4096);
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_EQ(::pread(fd, buf.data(), buf.size(), 2 << 20), 4096);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_TRUE(std::equal(buf.begin(), buf.end(), s.content["big.bin"].begin() + (2 << 20)));
    EXPECT_LT(ms, 2000);
    EXPECT_LT(s.receiver->progress().bytesReceived, 1u << 20)
        << "only the demanded range (and nothing in the background) arrived";

    // Controller gone: reads of missing ranges fail with EIO, never wrong bytes.
    s.connected = false;
    s.dropWire = true;
    s.receiver->setConnected(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    errno = 0;
    EXPECT_EQ(::pread(fd, buf.data(), buf.size(), 1 << 20), -1);
    EXPECT_EQ(errno, EIO);
    // Data that is already here stays readable.
    EXPECT_EQ(::pread(fd, buf.data(), buf.size(), 2 << 20), 4096);
    s.receiver->setConnected(true);
    s.connected = true;

    // Background hydration runs to completion; then the mount is detached and the same path is the real file.
    s.paused = false;
    ASSERT_TRUE(s.receiver->waitComplete(std::chrono::seconds(60))) << s.receiver->error();
    std::vector<std::uint8_t> whole(s.content["big.bin"].size());
    ASSERT_EQ(::pread(fd, whole.data(), whole.size(), 0), static_cast<ssize_t>(whole.size()));
    EXPECT_EQ(whole, s.content["big.bin"]);
    // A file manager's copy of a file in the lazy view (cp / Thunar copy the mode bits) is an ordinary writable
    // file. (Copied once the data is here: the rig parks background reads, and top.txt's is one of them.)
    const std::string copy = s.dir + "/copy-of-top.txt";
    fs::copy_file(files + "/top.txt", copy, fs::copy_options::overwrite_existing);
    ASSERT_EQ(::stat(copy.c_str(), &st), 0);
    EXPECT_TRUE(st.st_mode & S_IWUSR) << std::oct << (st.st_mode & 07777);
    EXPECT_EQ(st.st_mode & 0111, 0u);
    const int wfd = ::open(copy.c_str(), O_WRONLY | O_APPEND);
    EXPECT_GE(wfd, 0) << "the copy must be writable";
    if (wfd >= 0)
        ::close(wfd);
    mount->detach();
    EXPECT_FALSE(mounted(files));
    // The open descriptor (through the detached mount) still works ...
    EXPECT_EQ(::pread(fd, buf.data(), buf.size(), 0), 4096);
    ::close(fd);
    // ... and the paths now name the staged files.
    std::ifstream f(files + "/d/inner.dat", std::ios::binary);
    std::vector<std::uint8_t> inner((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    EXPECT_EQ(inner, s.content["d/inner.dat"]);
    // Same modes once the paths name the staged files: nothing changes under an application at the switch.
    ASSERT_EQ(::stat((files + "/d/inner.dat").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, static_cast<unsigned>(kLazyFileMode));
    ASSERT_EQ(::stat((files + "/d").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, static_cast<unsigned>(kLazyDirMode));
    for (int i = 0; i < 100 && !mount->finished(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_TRUE(mount->finished());
    mount.reset();
}
