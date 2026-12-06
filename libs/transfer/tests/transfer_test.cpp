// Sender <-> Receiver over an in-memory "wire" (every message is encoded and decoded, as on a real transport).
#include <gtest/gtest.h>
#include <sys/stat.h>

#include <atomic>
#include <filesystem>
#include <thread>

#include "remotewm/transfer/lazy_tree.h"
#include "remotewm/transfer/receiver.h"
#include "remotewm/transfer/sender.h"
#include "test_util.h"

using namespace remotewm;
using namespace remotewm::transfer;
using namespace remotewm::transfer::test;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

Message wire(const Message& m) {
    auto back = decode(encode(m));
    EXPECT_TRUE(back) << typeName(m);
    return *back;
}

struct Fixture {
    ScratchDir dir;
    std::shared_ptr<StagingRoot> root;
    LocalManifest local;
    std::unique_ptr<Sender> sender;
    std::shared_ptr<Receiver> receiver;
    std::map<std::string, std::vector<std::uint8_t>> content;  // wire path -> bytes
    std::vector<Message> sentToSender;                         // log
    std::function<void(Message&)> tamper;                      // sender -> receiver interceptor

    void addFile(const std::string& rel, std::size_t size, unsigned seed) {
        auto data = randomBytes(size, seed);
        writeFile(dir / ("src/" + rel), data);
        content[rel] = data;
    }
    void build(std::vector<std::string> top, ReceiverOptions ro = {}, bool speculative = false) {
        for (auto& t : top)
            t = dir / ("src/" + t);
        auto built = buildManifest(top);
        ASSERT_TRUE(built) << built.error().message;
        local = *built;
        auto src = FdFileSource::openAll(local);
        ASSERT_TRUE(src) << src.error().message;
        const TransferId id = TransferId::random();
        sender = std::make_unique<Sender>(id, local.manifest, *src);
        root = *StagingRoot::open(dir / "drops");
        auto offer = std::get<Offer>(wire(sender->offer(speculative)));
        auto r = Receiver::create(offer, root, ro);
        ASSERT_TRUE(r) << r.error().message;
        receiver = *r;
    }
    // One round: receiver -> sender, then everything the sender has -> receiver. Returns messages moved.
    std::size_t step(std::size_t maxSenderMessages = SIZE_MAX) {
        std::size_t moved = 0;
        for (auto& m : receiver->poll()) {
            Message w = wire(m);
            sentToSender.push_back(w);
            (void)sender->handle(w);
            ++moved;
        }
        for (std::size_t i = 0; i < maxSenderMessages; ++i) {
            auto m = sender->next();
            if (!m)
                break;
            Message w = wire(*m);
            if (tamper)
                tamper(w);
            (void)receiver->handle(w);
            ++moved;
        }
        return moved;
    }
    void run(int maxRounds = 100000) {
        for (int i = 0; i < maxRounds && step() > 0; ++i) {
        }
    }
    std::string staged(const std::string& localRel) const { return receiver->filesPath() + "/" + localRel; }
};

}  // namespace

TEST(Transfer, FilesAndNestedDirectoryArriveByteExact) {
    Fixture f;
    f.addFile("a.txt", 10, 1);
    f.addFile("b.bin", 3 * 128 * 1024 + 17, 2);
    f.addFile("empty", 0, 3);
    f.addFile("dir/sub/c.dat", 2 * 1024 * 1024 + 5, 4);
    f.addFile("dir/d.txt", 100, 5);
    f.build({"a.txt", "b.bin", "empty", "dir"});
    f.run();
    ASSERT_EQ(f.receiver->state(), Receiver::State::Complete) << f.receiver->error();
    EXPECT_EQ(f.sender->state(), Sender::State::Complete);
    for (const auto& [rel, data] : f.content) {
        EXPECT_EQ(readFile(f.staged(rel)), data) << rel;
        struct stat st{};
        ::stat(f.staged(rel).c_str(), &st);
        EXPECT_EQ(st.st_mode & 0111, 0u) << rel;
    }
    EXPECT_TRUE(fs::exists(f.receiver->filesPath() + "/../.complete"));
    EXPECT_TRUE(fs::is_empty(f.receiver->filesPath() + "/../.partial"));
    const Progress p = f.receiver->progress();
    EXPECT_EQ(p.filesComplete, 5u);
    EXPECT_EQ(p.bytesReceived, p.bytesTotal);
    auto tops = f.receiver->topLevelPaths();
    EXPECT_EQ(tops.size(), 4u);
}

TEST(Transfer, SmallFilesFirstAndBoundedWindow) {
    Fixture f;
    f.addFile("large1", 4 << 20, 1);
    f.addFile("small", 1000, 2);
    f.addFile("large2", 4 << 20, 3);
    ReceiverOptions ro;
    ro.windowBytes = 512 * 1024;
    ro.parallelFiles = 1;
    f.build({"large1", "small", "large2"}, ro);
    auto first = f.receiver->poll();
    ASSERT_GE(first.size(), 2u);
    EXPECT_TRUE(std::holds_alternative<Accept>(first[0]));
    auto& r = std::get<ReadRequest>(first[1]);
    EXPECT_EQ(f.local.manifest.find(r.entry)->path, "small");
    std::uint64_t inFlight = 0;
    for (auto& m : first)
        if (auto* q = std::get_if<ReadRequest>(&m))
            inFlight += q->length;
    EXPECT_LE(inFlight, 512u * 1024 + 128 * 1024);
    for (auto& m : first)
        (void)f.sender->handle(m);
    f.run();
    EXPECT_EQ(f.receiver->state(), Receiver::State::Complete);
}

TEST(Transfer, DemandReadJumpsTheQueueAndBlocksUntilItArrives) {
    Fixture f;
    f.addFile("huge", 8 << 20, 7);
    ReceiverOptions ro;
    ro.windowBytes = 256 * 1024;
    std::atomic<int> wakes{0};
    ro.wake = [&] { ++wakes; };
    f.build({"huge"}, ro);
    // Background requests go out first (the sender does not answer them yet).
    for (auto& m : f.receiver->poll())
        (void)f.sender->handle(wire(m));
    const std::uint32_t entry = f.local.manifest.entries[0].id;
    std::vector<std::uint8_t> got(4096);
    std::atomic<bool> done{false};
    Result<std::size_t> result = 0;
    std::thread reader([&] {
        result = f.receiver->read(entry, 6 << 20, got, 10s);  // far from the background cursor
        done = true;
    });
    // The demand read is the next thing the receiver asks for, with Demand priority.
    std::vector<Message> demand;
    for (int i = 0; i < 200 && demand.empty(); ++i) {
        std::this_thread::sleep_for(5ms);
        demand = f.receiver->poll();
    }
    ASSERT_FALSE(demand.empty());
    EXPECT_GT(wakes.load(), 0);
    auto* q = std::get_if<ReadRequest>(&demand[0]);
    ASSERT_TRUE(q);
    EXPECT_EQ(q->priority, Priority::Demand);
    EXPECT_EQ(q->offset, 6u << 20);
    EXPECT_FALSE(done.load());
    for (auto& m : demand)
        (void)f.sender->handle(wire(m));
    // The sender answers the demand read before the queued background reads.
    auto answer = f.sender->next();
    ASSERT_TRUE(answer);
    auto* d = std::get_if<Data>(&*answer);
    ASSERT_TRUE(d);
    EXPECT_EQ(d->offset, 6u << 20);
    (void)f.receiver->handle(wire(*answer));
    reader.join();
    ASSERT_TRUE(result) << result.error().message;
    EXPECT_EQ(*result, 4096u);
    EXPECT_TRUE(std::equal(got.begin(), got.end(), f.content["huge"].begin() + (6 << 20)));
    EXPECT_EQ(f.sender->stats().demandReads, 1u);
    // Hydration continues to completion; the hash covers data that arrived out of order.
    f.run();
    ASSERT_EQ(f.receiver->state(), Receiver::State::Complete) << f.receiver->error();
    EXPECT_EQ(readFile(f.staged("huge")), f.content["huge"]);
    // Reads after completion come from the final file.
    auto again = f.receiver->read(entry, (8 << 20) - 10, got, 1s);
    ASSERT_TRUE(again);
    EXPECT_EQ(*again, 10u);
}

TEST(Transfer, DisconnectFailsPendingReadsAndReconnectResumes) {
    Fixture f;
    f.addFile("file", 2 << 20, 9);
    ReceiverOptions ro;
    ro.windowBytes = 256 * 1024;
    f.build({"file"}, ro);
    f.step();  // part of it arrives
    const std::uint32_t entry = f.local.manifest.entries[0].id;
    std::vector<std::uint8_t> buf(100);
    ASSERT_TRUE(f.receiver->read(entry, 0, buf, 1s));
    f.receiver->setConnected(false);
    f.sender->reset();
    auto r = f.receiver->read(entry, (2 << 20) - 100, buf, 1s);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::IoError);  // never wrong bytes, never a hang
    EXPECT_TRUE(f.receiver->poll().empty());
    // A reader blocked at the moment of the disconnect fails too.
    f.receiver->setConnected(true);
    std::thread reader([&] { r = f.receiver->read(entry, (2 << 20) - 100, buf, 5s); });
    std::this_thread::sleep_for(50ms);
    f.receiver->setConnected(false);
    reader.join();
    EXPECT_FALSE(r);
    f.receiver->setConnected(true);
    f.run();
    ASSERT_EQ(f.receiver->state(), Receiver::State::Complete) << f.receiver->error();
    EXPECT_EQ(readFile(f.staged("file")), f.content["file"]);
}

TEST(Transfer, SizeLieMoreBytesThanDeclaredFailsTheTransfer) {
    Fixture f;
    f.addFile("f", 1000, 1);
    f.build({"f"});
    f.tamper = [](Message& m) {
        if (auto* d = std::get_if<Data>(&m))
            d->bytes.push_back(0x41);
    };
    f.run();
    EXPECT_EQ(f.receiver->state(), Receiver::State::Failed);
    EXPECT_EQ(f.receiver->error(), reason::kProtocol);
    EXPECT_EQ(f.sender->state(), Sender::State::Cancelled);  // the receiver told it
}

TEST(Transfer, DataForTheWrongRangeOrUnknownRequestIsRejected) {
    for (int variant = 0; variant < 3; ++variant) {
        Fixture f;
        f.addFile("f", 300000, 1);
        f.build({"f"});
        f.tamper = [&](Message& m) {
            if (auto* d = std::get_if<Data>(&m)) {
                if (variant == 0)
                    d->offset += 1;
                if (variant == 1)
                    d->req += 1000;
                if (variant == 2)
                    d->flags = kDataZstd;
            }
        };
        f.run();
        EXPECT_EQ(f.receiver->state(), Receiver::State::Failed) << variant;
        EXPECT_FALSE(fs::exists(f.staged("f"))) << variant;
    }
}

TEST(Transfer, SourceChangedOrCorruptedIsDetected) {
    // Corrupted on the way (or changed between reads): caught by the digest.
    Fixture g;
    g.addFile("f", 500000, 1);
    g.build({"f"});
    bool flipped = false;
    g.tamper = [&](Message& m) {
        if (auto* d = std::get_if<Data>(&m); d && !flipped) {
            flipped = true;
            d->bytes[0] ^= 0xff;  // corrupted on the way
        }
    };
    g.run();
    EXPECT_EQ(g.receiver->state(), Receiver::State::Failed);
    EXPECT_EQ(g.receiver->error(), reason::kHashMismatch);
    EXPECT_FALSE(fs::exists(g.staged("f")));
    // Truncated after the manifest: source_changed.
    Fixture h;
    h.addFile("f", 500000, 1);
    h.build({"f"});
    fs::resize_file(h.dir / "src/f", 1000);
    h.run();
    EXPECT_EQ(h.receiver->state(), Receiver::State::Failed);
    EXPECT_EQ(h.receiver->error(), reason::kSourceChanged);
}

TEST(Transfer, CancelMidTransferDeletesStagingAndStopsTheSender) {
    Fixture f;
    f.addFile("big", 4 << 20, 1);
    f.addFile("small", 10, 2);
    f.build({"big", "small"});
    f.step(3);
    const std::string staging = f.receiver->filesPath() + "/..";
    ASSERT_TRUE(fs::exists(staging));
    std::vector<std::uint8_t> buf(10);
    std::atomic<bool> failed{false};
    std::thread reader([&] {
        auto r = f.receiver->read(f.local.manifest.entries[0].id, (4 << 20) - 10, buf, 10s);
        failed = !r && r.error().code == ErrorCode::IoError;
    });
    std::this_thread::sleep_for(30ms);
    Cancel c = f.receiver->cancel(reason::kUser);
    reader.join();
    EXPECT_TRUE(failed.load());
    EXPECT_FALSE(fs::exists(f.dir / ("drops/" + f.receiver->id().str())));
    (void)f.sender->handle(wire(c));
    EXPECT_EQ(f.sender->state(), Sender::State::Cancelled);
    EXPECT_FALSE(f.sender->next());
    // Sender-side cancel reaches the receiver too.
    Fixture g;
    g.addFile("big", 4 << 20, 1);
    g.build({"big"});
    g.step(2);
    (void)g.receiver->handle(wire(g.sender->cancel(reason::kUser)));
    EXPECT_EQ(g.receiver->state(), Receiver::State::Failed);
    EXPECT_EQ(g.receiver->error(), "cancelled");
    EXPECT_TRUE(g.receiver->poll().empty());  // no Cancel echoed back
    g.receiver->discard();
    EXPECT_FALSE(fs::exists(g.dir / ("drops/" + g.receiver->id().str())));
}

TEST(Transfer, SpeculativeOfferPrefetchesOnlySmallFilesUntilCommit) {
    Fixture f;
    f.addFile("small1", 1000, 1);
    f.addFile("small2", 2000, 2);
    f.addFile("large", 3 << 20, 3);
    ReceiverOptions ro;
    ro.smallFileBytes = 64 * 1024;
    f.build({"small1", "small2", "large"}, ro, true);
    EXPECT_TRUE(f.receiver->speculative());
    f.run();
    EXPECT_EQ(f.receiver->state(), Receiver::State::Receiving);
    EXPECT_EQ(f.receiver->progress().filesComplete, 2u);
    EXPECT_EQ(f.receiver->fileStatus(f.local.manifest.entries[2].id), Receiver::FileStatus::Missing);
    f.receiver->commit();
    f.run();
    EXPECT_EQ(f.receiver->state(), Receiver::State::Complete);
}

TEST(Transfer, SenderRefusesReadsOutsideTheDeclaredFiles) {
    ScratchDir dir;
    writeFile(dir / "f", randomBytes(100, 1));
    writeFile(dir / "secret", randomBytes(100, 2));
    const std::vector<std::string> paths = {dir / "f"};
    auto local = *buildManifest(paths);
    auto src = *FdFileSource::openAll(local);
    const TransferId id = TransferId::random();
    Sender s(id, local.manifest, src);
    const std::uint32_t e = local.manifest.entries[0].id;
    for (auto [entry, off, len] : std::vector<std::tuple<std::uint32_t, std::uint64_t, std::uint32_t>>{
             {e, 50, 51}, {e, 101, 1}, {e + 1, 0, 10}, {e, UINT64_MAX - 5, 10}}) {
        ASSERT_TRUE(s.handle(ReadRequest{id, 1, entry, off, len, Priority::Background}));
        auto m = s.next();
        ASSERT_TRUE(m);
        auto* rf = std::get_if<ReadFailed>(&*m);
        ASSERT_TRUE(rf);
        EXPECT_EQ(rf->reason, reason::kBadRange);
    }
    // A file that grows after the manifest is only ever read up to its declared size.
    writeFile(dir / "f", randomBytes(200, 1));
    ASSERT_TRUE(s.handle(ReadRequest{id, 2, e, 0, 100, Priority::Background}));
    auto m = s.next();
    ASSERT_TRUE(std::holds_alternative<Data>(*m));
    EXPECT_EQ(std::get<Data>(*m).bytes.size(), 100u);
    // Persistent abuse ends the transfer.
    for (int i = 0; i < 20; ++i) {
        (void)s.handle(ReadRequest{id, 3, 999, 0, 1, Priority::Background});
        (void)s.next();
    }
    EXPECT_EQ(s.state(), Sender::State::Failed);
    // Receiver-bound messages sent to a sender are a protocol error.
    Sender s2(id, local.manifest, src);
    EXPECT_FALSE(s2.handle(Data{id, 1, e, 0, 0, {1}}));
}

TEST(Transfer, HostileNamesLandSanitisedInsideStaging) {
    ScratchDir dir;
    auto root = *StagingRoot::open(dir / "drops");
    Manifest m;
    m.entries = {Entry{1, "..\xE2\x80\xAE", EntryKind::Directory, 0, 0},
                 Entry{2, "..\xE2\x80\xAE/a\nb", EntryKind::File, 3, 0}, Entry{3, "CON", EntryKind::File, 3, 0},
                 Entry{4, std::string(255, 'x'), EntryKind::File, 3, 0},
                 Entry{5, "x\\..\\..\\y", EntryKind::File, 3, 0}};
    for (TargetOs os : {TargetOs::Linux, TargetOs::Windows}) {
        const TransferId id = TransferId::random();
        ReceiverOptions ro;
        ro.os = os;
        auto r = Receiver::create(Offer{id, m, false}, root, ro);
        ASSERT_TRUE(r) << r.error().message;
        std::map<std::uint32_t, std::vector<std::uint8_t>> data = {
            {2, {1, 2, 3}}, {3, {4, 5, 6}}, {4, {7, 8, 9}}, {5, {0, 0, 0}}};
        for (int round = 0; round < 10; ++round)
            for (auto& msg : (*r)->poll()) {
                if (auto* q = std::get_if<ReadRequest>(&msg)) {
                    (void)(*r)->handle(Data{id, q->req, q->entry, q->offset, 0, data[q->entry]});
                } else if (auto* g = std::get_if<DigestRequest>(&msg)) {
                    (void)(*r)->handle(DigestReply{id, g->entry, Sha256::of(data[g->entry])});
                }
            }
        ASSERT_EQ((*r)->state(), Receiver::State::Complete) << (*r)->error();
        const fs::path files = fs::canonical((*r)->filesPath());
        std::size_t count = 0;
        for (auto& p : fs::recursive_directory_iterator(files)) {
            ++count;
            const fs::path c = fs::canonical(p.path());
            EXPECT_TRUE(c.string().starts_with(files.string() + "/")) << c;
            EXPECT_EQ(p.path().filename().string().find('\n'), std::string::npos);
        }
        EXPECT_EQ(count, 5u);
        if (os == TargetOs::Windows) {
            EXPECT_TRUE(fs::exists(files / "_CON"));
            EXPECT_TRUE(fs::exists(files / "x_.._.._y"));
        }
        // Nothing next to the staging root.
        std::size_t rootEntries = 0;
        for (auto& p : fs::directory_iterator(dir / "drops")) {
            (void)p;
            ++rootEntries;
        }
        EXPECT_EQ(rootEntries, os == TargetOs::Linux ? 1u : 2u);
    }
    // Over the limits: refused before anything is created.
    Manifest many;
    for (std::uint32_t i = 1; i <= 11; ++i)
        many.entries.push_back(Entry{i, "f" + std::to_string(i), EntryKind::File, 1, 0});
    ReceiverOptions small;
    small.limits.maxEntries = 10;
    EXPECT_EQ(Receiver::create(Offer{TransferId::random(), many, false}, root, small).error().code,
              ErrorCode::ResourceExhausted);
}

TEST(Transfer, LazyTreeOperations) {
    Fixture f;
    f.addFile("top.txt", 5000, 1);
    f.addFile("dir/inner.bin", 300000, 2);
    f.build({"top.txt", "dir"});
    LazyTree tree(f.receiver);
    EXPECT_EQ(tree.size(), 4u);
    const auto* root = tree.node(LazyTree::kRootInode);
    ASSERT_TRUE(root && root->directory);
    EXPECT_EQ(root->children.size(), 2u);
    const auto* top = tree.lookup(LazyTree::kRootInode, "top.txt");
    ASSERT_TRUE(top);
    EXPECT_FALSE(top->directory);
    EXPECT_EQ(top->size, 5000u);
    const auto* dir = tree.lookup(LazyTree::kRootInode, "dir");
    ASSERT_TRUE(dir && dir->directory);
    const auto* inner = tree.lookup(dir->inode, "inner.bin");
    ASSERT_TRUE(inner);
    EXPECT_EQ(inner->parent, dir->inode);
    EXPECT_FALSE(tree.lookup(LazyTree::kRootInode, ".."));
    EXPECT_FALSE(tree.lookup(top->inode, "x"));
    EXPECT_FALSE(tree.node(999));
    // A read blocks until the transport delivers; driven from another thread here.
    std::atomic<bool> stop{false};
    std::thread pump([&] {
        while (!stop) {
            f.step();
            std::this_thread::sleep_for(1ms);
        }
    });
    std::vector<std::uint8_t> buf(4096);
    auto n = tree.read(inner->inode, 1000, buf, 5s);
    ASSERT_TRUE(n) << n.error().message;
    EXPECT_EQ(*n, 4096u);
    EXPECT_TRUE(std::equal(buf.begin(), buf.end(), f.content["dir/inner.bin"].begin() + 1000));
    auto tail = tree.read(top->inode, 4990, buf, 5s);
    ASSERT_TRUE(tail);
    EXPECT_EQ(*tail, 10u);
    EXPECT_FALSE(tree.read(dir->inode, 0, buf, 1s));
    ASSERT_TRUE(f.receiver->waitComplete(10s));
    stop = true;
    pump.join();
}
