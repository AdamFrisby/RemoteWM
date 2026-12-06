// Integration (Xvfb + openbox + the real remotewm-seamless-agent + real Qt XDND peers, label: integration) of protocol
// v4 (ADR 0012), driven through AgentClient:
//  (a) the controller sends 3 files + a nested directory, the agent stages them and injects a drop into a real
//      Qt window (Qt's own XDND target); the app receives file:// URLs of the staged files and reads them;
//  (b) drag-out: a real Qt drag source (QDrag) drags across its window edge, the controller triggers drag_out,
//      receives the manifest, pulls the content byte-exact and ends the drag as a copy;
//  (c) cancel mid-transfer removes the agent's staging;
//  (d) hostile names land sanitised inside the staging directory;
//  (e) lazy drop (only where FUSE works): a 512 MiB file is dropped at once, the app reads its first 4 KiB
//      immediately while hydration continues, and the path is a real staged file afterwards.
#include <sys/stat.h>

#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#include "per_window_fixture.h"
#include "remotewm/transfer/messages.h"

using namespace remotewm::seamless;
using namespace remotewm::seamless::testing_support;
namespace tr = remotewm::transfer;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

std::vector<std::uint8_t> randomBytes(std::size_t n, unsigned seed) {
    std::mt19937_64 rng(seed);
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; i += 8) {
        const std::uint64_t x = rng();
        for (std::size_t k = 0; k < 8 && i + k < n; ++k)
            v[i + k] = static_cast<std::uint8_t>(x >> (8 * k));
    }
    return v;
}
void writeFile(const std::string& p, const std::vector<std::uint8_t>& d) {
    fs::create_directories(fs::path(p).parent_path());
    std::ofstream(p, std::ios::binary)
        .write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));
}
std::vector<std::uint8_t> readFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
std::string sha(const std::vector<std::uint8_t>& d) {
    return tr::toHex(tr::Sha256::of(d));
}
std::string percentDecode(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

struct Report {
    bool done = false;
    std::string action, formats;
    long long dropMs = 0;
    std::vector<std::string> urls;
    struct Read {
        std::string path;
        long long bytes = 0, ms = 0;
        std::string sha;
    };
    std::vector<Read> reads;
};
Report parseReport(const std::string& text) {
    Report r;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream l(line);
        std::string kind;
        l >> kind;
        if (kind == "drop") {
            std::string a, f;
            l >> r.dropMs >> a >> f;
            r.action = a.substr(a.find('=') + 1);
            r.formats = f.substr(f.find('=') + 1);
        } else if (kind == "url") {
            std::string u;
            l >> u;
            r.urls.push_back(u);
        } else if (kind == "read") {
            Report::Read rd;
            l >> rd.bytes >> rd.ms >> rd.sha;
            std::getline(l, rd.path);
            if (!rd.path.empty() && rd.path[0] == ' ')
                rd.path.erase(0, 1);
            r.reads.push_back(rd);
        } else if (kind == "done") {
            r.done = true;
        }
    }
    return r;
}

// Serves deterministic bytes for a manifest built in memory (hostile-name test).
struct PatternSource : tr::FileSource {
    remotewm::Status read(const tr::Entry& e, std::uint64_t offset, std::span<std::uint8_t> out) override {
        for (std::size_t i = 0; i < out.size(); ++i)
            out[i] = static_cast<std::uint8_t>((e.id * 31 + offset + i) & 0xff);
        return {};
    }
};

long long epochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace

class DndFixture : public PerWindowFixture {
protected:
    void SetUp() override {
        PerWindowFixture::SetUp();
        if (IsSkipped())
            return;
        if (!fs::exists(REMOTEWM_DND_TARGET_PATH) || !fs::exists(REMOTEWM_DND_SOURCE_PATH))
            GTEST_SKIP() << "Qt test apps not built";
        // Scratch space on the build tree's drive, never /tmp (RAM-backed on the dev machines).
        scratch_ = fs::current_path().string() + "/remotewm-dnd-it-" + std::to_string(getpid());
        fs::remove_all(scratch_);
        fs::create_directories(scratch_);
        staging_ = scratch_ + "/agent-cache/remotewm-host/drops";
        setenv("REMOTEWM_AGENT_STAGING_DIR", staging_.c_str(), 1);
    }
    void TearDown() override {
        client_.reset();
        PerWindowFixture::TearDown();
        unsetenv("REMOTEWM_AGENT_STAGING_DIR");
        unsetenv("REMOTEWM_AGENT_NO_LAZY");
        // A lazy mount left behind by a failed test must not keep the directory busy.
        if (!scratch_.empty()) {
            (void)!std::system(("for m in $(grep -o '" + scratch_ +
                                "[^ ]*' /proc/mounts 2>/dev/null); do fusermount3 -u -z \"$m\"; done")
                                   .c_str());
            fs::remove_all(scratch_);
        }
    }
    void connectV4() {
        startSocketAgent();
        AgentClientOptions o;
        o.backoffInitialMs = 50;
        o.backoffMaxMs = 200;
        o.client = {"dnd-test", "DnD test", "#336699"};
        client_ = std::make_unique<AgentClient>(AgentEndpoint::unixSocket(sock_), remotewm::SessionId::generate(),
                                                remotewm::EndpointId::generate(), o);
        ASSERT_TRUE(client_->start());
        ASSERT_TRUE(until([&] { return client_->protocolVersion() == 4 && client_->capabilities().transfer; }))
            << "no v4: version " << client_->protocolVersion();
        EXPECT_TRUE(client_->capabilities().dropInject);
        EXPECT_TRUE(client_->capabilities().dragOut);
    }
    pid_t app(const std::vector<std::string>& argv) {
        const pid_t p = spawn(argv, display_);
        clients_.push_back(p);
        return p;
    }
    RemoteWindowId windowOf(const std::string& title) {
        std::optional<TrackedWindow> w;
        EXPECT_TRUE(until([&] {
            w = find(title);
            return w && w->window.state.mapped;
        })) << title
            << " did not appear";
        return w ? w->window.id : 0;
    }
    template <typename T>
    const T* lastEvent(const std::function<bool(const T&)>& match = {}) const {
        for (auto it = events_.rbegin(); it != events_.rend(); ++it)
            if (auto* p = std::get_if<T>(&*it); p && (!match || match(*p)))
                return p;
        return nullptr;
    }
    const TransferFinished* finished(const tr::TransferId& id) const {
        return lastEvent<TransferFinished>([&](const TransferFinished& f) { return f.id == id; });
    }
    std::string resultOf(const remotewm::Result<std::uint64_t>& req, int timeoutMs = 20000) {
        if (!req)
            return "local: " + req.error().message;
        if (!until([&] { return result(*req).has_value(); }, timeoutMs))
            return "no result";
        return result(*req)->ok ? "ok" : result(*req)->error;
    }
    Report waitReport(const std::string& file, int timeoutMs = 20000) {
        Report r;
        until(
            [&] {
                r = parseReport(slurp(file));
                return r.done;
            },
            timeoutMs);
        return r;
    }

    std::string scratch_, staging_;
};

TEST_F(DndFixture, StagedFilesAndANestedDirectoryAreDroppedIntoARealQtTarget) {
    setenv("REMOTEWM_AGENT_NO_LAZY", "1", 1);  // the staged path (lazy drops have their own test)
    connectV4();
    EXPECT_FALSE(client_->capabilities().lazyTree);
    const std::string report = scratch_ + "/target.report";
    app({REMOTEWM_DND_TARGET_PATH, "DropTarget", report});
    const RemoteWindowId target = windowOf("DropTarget");
    ASSERT_NE(target, 0u);

    std::map<std::string, std::vector<std::uint8_t>> content = {{"one.txt", randomBytes(17, 1)},
                                                                {"two words.bin", randomBytes(300000, 2)},
                                                                {"three%.dat", randomBytes(1, 3)},
                                                                {"folder/inner.txt", randomBytes(5000, 4)},
                                                                {"folder/deeper/last.bin", randomBytes(700000, 5)}};
    for (const auto& [rel, data] : content)
        writeFile(scratch_ + "/src/" + rel, data);
    const std::vector<std::string> paths = {scratch_ + "/src/one.txt", scratch_ + "/src/two words.bin",
                                            scratch_ + "/src/three%.dat", scratch_ + "/src/folder"};
    auto local = tr::buildManifest(paths);
    ASSERT_TRUE(local);
    auto src = tr::FdFileSource::openAll(*local);
    ASSERT_TRUE(src);
    auto id = client_->offerFiles(local->manifest, *src);
    ASSERT_TRUE(id) << id.error().message;
    ASSERT_TRUE(until([&] { return finished(*id) != nullptr; }, 30000)) << "transfer did not finish";
    ASSERT_TRUE(finished(*id)->ok) << finished(*id)->error;
    const std::string files = staging_ + "/" + id->str() + "/files";
    for (const auto& [rel, data] : content)
        EXPECT_EQ(readFile(files + "/" + rel), data) << rel;
    struct stat st{};
    ASSERT_EQ(::stat((staging_ + "/" + id->str()).c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0700u);

    EXPECT_EQ(resultOf(client_->drop(target, {150, 120}, *id, kDropCopy | kDropMove)), "ok");
    const Report r = waitReport(report);
    ASSERT_TRUE(r.done) << slurp(report);
    EXPECT_EQ(r.action, "copy");
    ASSERT_EQ(r.urls.size(), 4u) << slurp(report);
    std::set<std::string> got;
    for (const auto& u : r.urls) {
        ASSERT_TRUE(u.starts_with("file://")) << u;
        got.insert(percentDecode(u.substr(7)));
    }
    EXPECT_EQ(got, (std::set<std::string>{files + "/one.txt", files + "/two words.bin", files + "/three%.dat",
                                          files + "/folder"}));
    ASSERT_EQ(r.reads.size(), 3u) << "the app reads the three top-level files";
    for (const auto& rd : r.reads) {
        const std::string rel = rd.path.substr(files.size() + 1);
        EXPECT_EQ(rd.sha, sha(content[rel])) << rel;
    }
}

TEST_F(DndFixture, DragOutOfARealQtSourcePullsTheFilesByteExact) {
    connectV4();
    const std::vector<std::uint8_t> a = randomBytes(123457, 7), b = randomBytes(10, 8);
    writeFile(scratch_ + "/remote/alpha.bin", a);
    writeFile(scratch_ + "/remote/beta.txt", b);
    const std::string report = scratch_ + "/source.report";
    app({REMOTEWM_DND_SOURCE_PATH, "DragSource", report, scratch_ + "/remote/alpha.bin",
         scratch_ + "/remote/beta.txt"});
    const RemoteWindowId source = windowOf("DragSource");
    ASSERT_NE(source, 0u);
    const auto w = find("DragSource");
    ASSERT_TRUE(w);
    // The user presses in the remote window and drags towards its right edge (through the agent, as the shell
    // would), and the local pointer leaves the window frame with the button held. Now and then Qt's drag starts but
    // never enters the agent's catch window (drag_out answers no_drag; seen ~1 in 4 gestures in CI and locally):
    // release and redo the gesture, as a user would (the source reports an ignored drop, which is discarded).
    // Any other answer fails.
    const auto dragOutAt = [&](int y) -> std::string {
        std::string error;
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (attempt > 0) {
                (void)client_->sendPointer(source, {PointerInput::Action::ButtonUp, 280, y, 1});
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                fs::remove(report);
            }
            EXPECT_EQ(resultOf(client_->sendPointer(source, {PointerInput::Action::ButtonDown, 100, y, 1})), "ok");
            for (int x = 110; x <= 280; x += 10) {
                (void)client_->sendPointer(source, {PointerInput::Action::Move, x, y});
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            auto out = client_->dragOut(source, {280, y}, 1);
            if (!out)
                return "drag_out request failed";
            if (!until([&] { return result(*out).has_value(); }, 10000))
                return "drag_out never answered";
            error = result(*out)->ok ? std::string() : result(*out)->error;
            if (error != "no_drag")
                break;
        }
        return error;
    };
    ASSERT_EQ(dragOutAt(100), "");
    const auto* ready = lastEvent<DragSourceReady>();
    ASSERT_TRUE(ready);
    EXPECT_EQ(ready->source.files, 2u);
    EXPECT_EQ(ready->source.bytes, a.size() + b.size());
    auto id = tr::TransferId::parse(ready->source.transfer);
    ASSERT_TRUE(id);
    auto root = tr::StagingRoot::open(scratch_ + "/controller-drops");
    ASSERT_TRUE(root);
    ASSERT_TRUE(client_->pullTransfer(*id, *root));
    ASSERT_TRUE(until([&] { return finished(*id) != nullptr; }, 30000));
    const auto* fin = finished(*id);
    ASSERT_TRUE(fin->ok) << fin->error;
    EXPECT_EQ(fin->direction, TransferDirection::FromAgent);
    EXPECT_EQ(readFile(fin->stagedPath + "/alpha.bin"), a);
    EXPECT_EQ(readFile(fin->stagedPath + "/beta.txt"), b);
    // The local drop happened: the remote source sees a completed COPY (it must not delete anything).
    EXPECT_EQ(resultOf(client_->endDragOut(*id, true)), "ok");
    ASSERT_TRUE(until([&] { return slurp(report) == "result copy\n"; }, 10000)) << "source reported: " << slurp(report);
    EXPECT_TRUE(fs::exists(scratch_ + "/remote/alpha.bin"));
    // A second drag-out that is cancelled: the source sees an ignored drop.
    fs::remove(report);
    ASSERT_EQ(dragOutAt(120), "");
    auto id2 = tr::TransferId::parse(lastEvent<DragSourceReady>()->source.transfer);
    ASSERT_TRUE(id2);
    EXPECT_NE(*id2, *id);
    EXPECT_EQ(resultOf(client_->endDragOut(*id2, false)), "ok");
    ASSERT_TRUE(until([&] { return slurp(report) == "result ignore\n"; }, 10000))
        << "source reported: " << slurp(report);
    // Nothing was dragged: drag_out answers no_drag.
    EXPECT_EQ(resultOf(client_->dragOut(source, {150, 150}, 1)), "no_drag");
}

TEST_F(DndFixture, CancelMidTransferRemovesTheAgentStaging) {
    setenv("REMOTEWM_AGENT_NO_LAZY", "1", 1);
    connectV4();
    const std::string big = scratch_ + "/src/big.bin";
    {
        // 256 MiB sparse: hashing / transfer takes long enough to cancel in the middle.
        fs::create_directories(scratch_ + "/src");
        std::ofstream(big, std::ios::binary).put('x');
        fs::resize_file(big, 256ull << 20);
    }
    const std::vector<std::string> paths = {big};
    auto local = tr::buildManifest(paths);
    ASSERT_TRUE(local);
    auto id = client_->offerFiles(local->manifest, *tr::FdFileSource::openAll(*local));
    ASSERT_TRUE(id);
    ASSERT_TRUE(until([&] {
        auto* p = lastEvent<TransferProgressed>(
            [&](const TransferProgressed& e) { return e.id == *id && e.progress.bytesReceived > 0; });
        return p != nullptr;
    }));
    ASSERT_TRUE(fs::exists(staging_ + "/" + id->str()));
    ASSERT_TRUE(client_->cancelTransfer(*id));
    ASSERT_TRUE(until([&] { return finished(*id) != nullptr; }));
    EXPECT_FALSE(finished(*id)->ok);
    EXPECT_EQ(finished(*id)->error, "cancelled");
    EXPECT_TRUE(until([&] { return !fs::exists(staging_ + "/" + id->str()); }, 10000)) << "agent kept the staged data";
    // A drop of a cancelled transfer is refused.
    app({REMOTEWM_DND_TARGET_PATH, "DropTarget2", scratch_ + "/t2.report"});
    const RemoteWindowId target = windowOf("DropTarget2");
    EXPECT_EQ(resultOf(client_->drop(target, {50, 50}, *id)), "unknown_transfer");
}

TEST_F(DndFixture, HostileNamesLandSanitisedInsideTheStagingDirectory) {
    setenv("REMOTEWM_AGENT_NO_LAZY", "1", 1);
    connectV4();
    tr::Manifest m;
    m.entries = {tr::Entry{1, "..\xE2\x80\xAE", tr::EntryKind::Directory, 0, 0},
                 tr::Entry{2, "..\xE2\x80\xAE/a\nb.txt", tr::EntryKind::File, 10, 0},
                 tr::Entry{3, "CON", tr::EntryKind::File, 10, 0},
                 tr::Entry{4, "x\\..\\..\\y", tr::EntryKind::File, 10, 0},
                 tr::Entry{5, "-rf", tr::EntryKind::File, 3, 0},
                 tr::Entry{6, std::string(255, 'n'), tr::EntryKind::File, 1, 0}};
    auto id = client_->offerFiles(m, std::make_shared<PatternSource>());
    ASSERT_TRUE(id);
    ASSERT_TRUE(until([&] { return finished(*id) != nullptr; }, 20000));
    ASSERT_TRUE(finished(*id)->ok) << finished(*id)->error;
    const fs::path files = fs::canonical(staging_ + "/" + id->str() + "/files");
    std::size_t count = 0;
    for (const auto& e : fs::recursive_directory_iterator(files)) {
        ++count;
        const std::string c = fs::canonical(e.path()).string();
        EXPECT_TRUE(c.starts_with(files.string() + "/")) << c;
        EXPECT_EQ(e.path().filename().string().find('\n'), std::string::npos);
        EXPECT_EQ(e.path().filename().string().find("\xE2\x80\xAE"), std::string::npos);
        if (e.is_regular_file()) {
            EXPECT_EQ(fs::status(e.path()).permissions() & fs::perms::owner_exec, fs::perms::none);
        }
    }
    EXPECT_EQ(count, 6u);
    EXPECT_TRUE(fs::exists(files / ".._" / "a_b.txt"));
    // Nothing escaped next to the staging root.
    std::size_t rootEntries = 0;
    for (const auto& e : fs::directory_iterator(staging_)) {
        (void)e;
        ++rootEntries;
    }
    EXPECT_EQ(rootEntries, 1u);
    EXPECT_FALSE(fs::exists(fs::path(staging_).parent_path() / "y"));
}

TEST_F(DndFixture, LazyDropOfA512MiBFileIsAvailableAtOnceAndHydratesInTheBackground) {
    connectV4();
    if (!client_->capabilities().lazyTree)
        GTEST_SKIP() << "the agent has no lazy tree here (FUSE unavailable: /dev/fuse or fusermount3)";
    const std::string report = scratch_ + "/lazy.report";
    app({REMOTEWM_DND_TARGET_PATH, "LazyTarget", report, "--read", "4096"});
    const RemoteWindowId target = windowOf("LazyTarget");
    ASSERT_NE(target, 0u);
    const std::string big = scratch_ + "/src/big.bin";
    {
        // 512 MiB: random first MiB (so the first 4 KiB are checkable), sparse rest.
        writeFile(big, randomBytes(1u << 20, 42));
        fs::resize_file(big, 512ull << 20);
    }
    const auto head = randomBytes(1u << 20, 42);
    const std::vector<std::uint8_t> first4k(head.begin(), head.begin() + 4096);
    const std::vector<std::string> paths = {big};
    auto local = tr::buildManifest(paths);
    ASSERT_TRUE(local);
    const long long t0 = epochMs();
    auto id = client_->offerFiles(local->manifest, *tr::FdFileSource::openAll(*local));
    ASSERT_TRUE(id);
    auto drop = client_->drop(target, {100, 100}, *id);
    ASSERT_TRUE(drop);
    const Report r = waitReport(report, 20000);
    ASSERT_TRUE(r.done) << slurp(report);
    const long long dropLatency = r.dropMs - t0;
    ASSERT_EQ(r.reads.size(), 1u);
    EXPECT_EQ(r.reads[0].bytes, 4096);
    EXPECT_EQ(r.reads[0].sha, sha(first4k));
    std::printf("[ lazy ] drop reached the app %lld ms after the offer; first 4 KiB read in %lld ms\n", dropLatency,
                r.reads[0].ms);
    EXPECT_LT(dropLatency, 1500) << "the drop must not wait for the 512 MiB";
    EXPECT_LT(r.reads[0].ms, 1000);
    // Hydration was still going on when the app had its bytes...
    const bool finishedBeforeDrop = finished(*id) != nullptr;
    EXPECT_FALSE(finishedBeforeDrop) << "hydration finished before the app read: the test did not show laziness";
    EXPECT_EQ(resultOf(drop), "ok");
    // ... and completes; the same path then names the real staged file (mount detached).
    ASSERT_TRUE(until([&] { return finished(*id) != nullptr; }, 120000)) << "hydration did not complete";
    ASSERT_TRUE(finished(*id)->ok) << finished(*id)->error;
    const std::string staged = staging_ + "/" + id->str() + "/files/big.bin";
    ASSERT_TRUE(
        until([&] { return slurp("/proc/mounts").find(staging_ + "/" + id->str()) == std::string::npos; }, 10000))
        << "mount not detached";
    EXPECT_EQ(fs::file_size(staged), 512ull << 20);
    std::ifstream f(staged, std::ios::binary);
    std::vector<std::uint8_t> got(4096);
    f.read(reinterpret_cast<char*>(got.data()), 4096);
    EXPECT_EQ(got, first4k);
}
