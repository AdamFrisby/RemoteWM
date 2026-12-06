// AgentClient protocol v4 (ADR 0012) against an in-process fake agent: negotiation, drop / drag-out requests,
// and real transfers in both directions over the dedicated transfer connection. The real X11 agent is covered
// in tools/seamless-agent/tests.
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <thread>

#include "remotewm/seamless/agent_client.h"

using namespace remotewm::seamless;
using remotewm::ErrorCode;
namespace tr = remotewm::transfer;
namespace fs = std::filesystem;

namespace {

struct FakeAgent {
    std::string path;
    int listener = -1;
    FakeAgent() {
        path = ::testing::TempDir() + "/remotewm_fake_agent4_" + std::to_string(getpid()) + ".sock";
        ::unlink(path.c_str());
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, path.c_str(), path.size());
        listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
        EXPECT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&sa), sizeof sa), 0);
        EXPECT_EQ(::listen(listener, 4), 0);
    }
    ~FakeAgent() {
        ::close(listener);
        ::unlink(path.c_str());
    }
    int accept() { return ::accept(listener, nullptr, nullptr); }
};

void say(int fd, const std::string& s) {
    ASSERT_EQ(::write(fd, s.data(), s.size()), static_cast<ssize_t>(s.size()));
}
std::string readLine(int fd) {
    std::string out;
    char c;
    while (::read(fd, &c, 1) == 1 && c != '\n')
        out.push_back(c);
    return out;
}

Hello helloV4() {
    Hello h{
        1,
        "fake/4",
        SeamlessMode::RegionCarved,
        {"window_list", "focus", "raise", "input", "multi_input", "presence", "transfer", "drop_inject", "drag_out"},
        800,
        600};
    h.maxVersion = 4;
    return h;
}

template <typename Pred>
bool pump(AgentClient& c, std::vector<AgentClientEvent>& all, Pred pred, int timeoutMs = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        for (auto& e : c.drainEvents())
            all.push_back(std::move(e));
        if (pred())
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        c.waitForEvents(20);
    }
}
template <typename T>
const T* last(const std::vector<AgentClientEvent>& ev) {
    for (auto it = ev.rbegin(); it != ev.rend(); ++it)
        if (auto* p = std::get_if<T>(&*it))
            return p;
    return nullptr;
}

AgentClientOptions options() {
    AgentClientOptions o;
    o.backoffInitialMs = 20;
    o.backoffMaxMs = 100;
    o.client = {"laptop-1", "Laptop", "#3366cc"};
    return o;
}

// Main connection up to a v4 hello_ack.
int negotiate(FakeAgent& agent, AgentClient& c, std::vector<AgentClientEvent>& ev) {
    const int fd = agent.accept();
    DesktopSnapshot s;
    s.desktopWidth = 800;
    s.desktopHeight = 600;
    say(fd, encode(helloV4()) + encode(s, 2));
    auto hello = parseRequest(readLine(fd));
    EXPECT_TRUE(hello);
    EXPECT_EQ(hello->hello.version, 4);
    EXPECT_FALSE(hello->hello.transfer) << "the main connection does not carry transfers";
    HelloAck ack;
    ack.req = hello->req;
    ack.version = 4;
    say(fd, encode(ack));
    EXPECT_TRUE(pump(c, ev, [&] { return c.protocolVersion() == 4 && c.capabilities().transfer; }));
    return fd;
}

// The agent side of the transfer connection: hello handshake, then a message pump. `produce` returns the next
// messages to send (receiver->poll / sender->next); `consume` handles one incoming message.
struct Peer {
    int fd = -1;
    std::atomic<bool> stop{false};
    std::thread thread;
    void run(std::function<std::vector<tr::Message>()> produce, std::function<void(const tr::Message&)> consume) {
        thread = std::thread([this, produce, consume] {
            StreamFramer framer(1 << 20, tr::maxMessageBytes() + 16);
            framer.enableBinary();
            while (!stop) {
                std::string out;
                for (auto& m : produce())
                    out += encodeTransferMessage(tr::encode(m));
                if (!out.empty() &&
                    ::send(fd, out.data(), out.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(out.size()))
                    return;
                pollfd p{fd, POLLIN, 0};
                if (::poll(&p, 1, 5) <= 0)
                    continue;
                char buf[65536];
                const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
                if (n <= 0)
                    return;
                ASSERT_TRUE(framer.feed(std::string_view(buf, static_cast<std::size_t>(n))));
                while (auto item = framer.next()) {
                    auto* bin = std::get_if<BinaryMessage>(&*item);
                    ASSERT_TRUE(bin);
                    auto m = tr::decode(
                        std::span(reinterpret_cast<const std::uint8_t*>(bin->payload.data()), bin->payload.size()));
                    ASSERT_TRUE(m);
                    consume(*m);
                }
            }
        });
    }
    ~Peer() {
        stop = true;
        if (thread.joinable())
            thread.join();
        if (fd >= 0)
            ::close(fd);
    }
};

int acceptTransferConnection(FakeAgent& agent) {
    const int fd = agent.accept();
    auto hello = parseRequest(readLine(fd));  // sent before the agent's hello (protocol.h v4)
    EXPECT_TRUE(hello);
    EXPECT_EQ(hello->kind, Request::Kind::Hello);
    EXPECT_TRUE(hello->hello.transferOnly);
    EXPECT_EQ(hello->hello.version, 4);
    HelloAck ack;
    ack.req = hello->req;
    ack.version = 4;
    ack.transfer = true;
    say(fd, encode(helloV4()) + encode(ack));
    return fd;
}

struct Scratch {
    std::string path;
    Scratch() {
        path = fs::current_path().string() + "/remotewm-agent-v4-test-" + std::to_string(getpid()) + "-" +
               std::to_string(std::rand());
        fs::create_directories(path);
    }
    ~Scratch() { fs::remove_all(path); }
};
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
std::vector<std::uint8_t> readFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST(AgentClientV4, NegotiatesV4AndSendsDropAndDragOutRequests) {
    FakeAgent agent;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                  remotewm::EndpointId::generate(), options());
    std::vector<AgentClientEvent> ev;
    const auto id = tr::TransferId::random();
    EXPECT_EQ(c.drop(1, {1, 2}, id).error().code, ErrorCode::Unavailable);
    ASSERT_TRUE(c.start());
    const int fd = negotiate(agent, c, ev);
    EXPECT_TRUE(c.capabilities().dropInject);
    EXPECT_TRUE(c.capabilities().dragOut);
    EXPECT_FALSE(c.capabilities().lazyTree);
    auto req = c.drop(42, {10, 20}, id, kDropCopy | kDropMove);
    ASSERT_TRUE(req);
    auto r = parseRequest(readLine(fd));
    ASSERT_TRUE(r);
    EXPECT_EQ(r->kind, Request::Kind::Drop);
    EXPECT_EQ(r->window, 42u);
    EXPECT_EQ(r->point, (Point{10, 20}));
    EXPECT_EQ(r->transfer, id.str());
    EXPECT_EQ(r->dropActions, kDropCopy | kDropMove);
    say(fd, encode(RequestResult{*req, false, "no_drop_target"}));
    ASSERT_TRUE(pump(c, ev, [&] {
        auto* rc = last<RequestCompleted>(ev);
        return rc && rc->result.req == *req;
    }));
    EXPECT_EQ(last<RequestCompleted>(ev)->result.error, "no_drop_target");

    auto out = c.dragOut(42, {-3, 50}, 1);
    ASSERT_TRUE(out);
    r = parseRequest(readLine(fd));
    ASSERT_TRUE(r);
    EXPECT_EQ(r->kind, Request::Kind::DragOut);
    EXPECT_EQ(r->buttons, 1u);
    say(fd, encode(DragSource{*out, id.str(), 2, 99}) + encode(RequestResult{*out, true, ""}));
    ASSERT_TRUE(pump(c, ev, [&] { return last<DragSourceReady>(ev) != nullptr; }));
    EXPECT_EQ(last<DragSourceReady>(ev)->source.transfer, id.str());
    EXPECT_EQ(last<DragSourceReady>(ev)->source.files, 2u);
    auto end = c.endDragOut(id, true);
    ASSERT_TRUE(end);
    r = parseRequest(readLine(fd));
    EXPECT_EQ(r->kind, Request::Kind::DragOutEnd);
    EXPECT_TRUE(r->dropped);
    c.stop();
    ::close(fd);
}

TEST(AgentClientV4, V3AgentMeansNoTransfers) {
    FakeAgent agent;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                  remotewm::EndpointId::generate(), options());
    std::vector<AgentClientEvent> ev;
    ASSERT_TRUE(c.start());
    const int fd = agent.accept();
    Hello h = helloV4();
    h.maxVersion = 3;
    say(fd, encode(h));
    auto hello = parseRequest(readLine(fd));
    ASSERT_TRUE(hello);
    EXPECT_EQ(hello->hello.version, 3);
    HelloAck ack;
    ack.req = hello->req;
    ack.version = 3;
    say(fd, encode(ack));
    ASSERT_TRUE(pump(c, ev, [&] { return c.protocolVersion() == 3; }));
    EXPECT_FALSE(c.capabilities().transfer);
    EXPECT_EQ(c.drop(1, {0, 0}, tr::TransferId::random()).error().code, ErrorCode::Unsupported);
    EXPECT_EQ(c.offerFiles({}, std::make_shared<tr::FdFileSource>()).error().code, ErrorCode::Unsupported);
    c.stop();
    ::close(fd);
}

TEST(AgentClientV4, OfferedFilesReachTheAgentOverTheTransferConnection) {
    Scratch dir;
    writeFile(dir.path + "/src/a.txt", bytes(1000, 1));
    writeFile(dir.path + "/src/tree/b.bin", bytes(700000, 2));
    writeFile(dir.path + "/src/tree/sub/c", {});
    const std::vector<std::string> paths = {dir.path + "/src/a.txt", dir.path + "/src/tree"};
    auto local = tr::buildManifest(paths);
    ASSERT_TRUE(local);
    auto source = tr::FdFileSource::openAll(*local);
    ASSERT_TRUE(source);

    FakeAgent agent;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                  remotewm::EndpointId::generate(), options());
    std::vector<AgentClientEvent> ev;
    ASSERT_TRUE(c.start());
    const int main = negotiate(agent, c, ev);
    auto id = c.offerFiles(local->manifest, *source);
    ASSERT_TRUE(id) << id.error().message;

    auto root = *tr::StagingRoot::open(dir.path + "/agent-drops");
    std::shared_ptr<tr::Receiver> receiver;
    std::mutex m;
    Peer peer;
    peer.fd = acceptTransferConnection(agent);
    peer.run(
        [&] {
            std::lock_guard lock(m);
            return receiver ? receiver->poll() : std::vector<tr::Message>{};
        },
        [&](const tr::Message& msg) {
            std::lock_guard lock(m);
            if (auto* o = std::get_if<tr::Offer>(&msg)) {
                auto r = tr::Receiver::create(*o, root);
                ASSERT_TRUE(r);
                receiver = *r;
            } else if (receiver) {
                (void)receiver->handle(msg);
            }
        });
    ASSERT_TRUE(pump(c, ev, [&] { return last<TransferFinished>(ev) != nullptr; }, 20000));
    const auto* fin = last<TransferFinished>(ev);
    EXPECT_TRUE(fin->ok) << fin->error;
    EXPECT_EQ(fin->id, *id);
    EXPECT_EQ(fin->direction, TransferDirection::ToAgent);
    ASSERT_TRUE(receiver);
    EXPECT_EQ(readFile(receiver->filesPath() + "/a.txt"), bytes(1000, 1));
    EXPECT_EQ(readFile(receiver->filesPath() + "/tree/b.bin"), bytes(700000, 2));
    EXPECT_TRUE(fs::exists(receiver->filesPath() + "/tree/sub/c"));
    const auto* started = last<TransferStarted>(ev);
    ASSERT_TRUE(started);
    EXPECT_EQ(started->manifest.entries.size(), 5u);
    c.stop();
    ::close(main);
}

TEST(AgentClientV4, PulledDragOutContentArrivesAndCancelReachesTheAgent) {
    Scratch dir;
    writeFile(dir.path + "/remote/x.dat", bytes(300000, 5));
    writeFile(dir.path + "/remote/y.txt", bytes(10, 6));
    const std::vector<std::string> paths = {dir.path + "/remote/x.dat", dir.path + "/remote/y.txt"};
    auto local = tr::buildManifest(paths);
    ASSERT_TRUE(local);
    const auto id = tr::TransferId::random();
    tr::Sender sender(id, local->manifest, *tr::FdFileSource::openAll(*local));
    bool pulled = false;

    FakeAgent agent;
    AgentClient c(AgentEndpoint::unixSocket(agent.path), remotewm::SessionId::generate(),
                  remotewm::EndpointId::generate(), options());
    std::vector<AgentClientEvent> ev;
    ASSERT_TRUE(c.start());
    const int main = negotiate(agent, c, ev);
    auto root = *tr::StagingRoot::open(dir.path + "/controller-drops");
    ASSERT_TRUE(c.pullTransfer(id, root));
    std::mutex m;
    Peer peer;
    peer.fd = acceptTransferConnection(agent);
    peer.run(
        [&] {
            std::lock_guard lock(m);
            std::vector<tr::Message> out;
            while (auto msg = sender.next())
                out.push_back(*msg);
            return out;
        },
        [&](const tr::Message& msg) {
            std::lock_guard lock(m);
            if (std::holds_alternative<tr::Pull>(msg))
                pulled = true;
            (void)sender.handle(msg);
        });
    ASSERT_TRUE(pump(c, ev, [&] { return last<TransferFinished>(ev) != nullptr; }, 20000));
    const auto* fin = last<TransferFinished>(ev);
    ASSERT_TRUE(fin->ok) << fin->error;
    EXPECT_EQ(fin->direction, TransferDirection::FromAgent);
    EXPECT_EQ(readFile(fin->stagedPath + "/x.dat"), bytes(300000, 5));
    EXPECT_EQ(readFile(fin->stagedPath + "/y.txt"), bytes(10, 6));
    // The receiver's final acknowledgement reaches the sender on the peer thread, after TransferFinished.
    EXPECT_TRUE(pump(c, ev, [&] {
        std::lock_guard lock(m);
        return sender.state() == tr::Sender::State::Complete;
    }));
    {
        std::lock_guard lock(m);
        EXPECT_TRUE(pulled);
        EXPECT_EQ(sender.state(), tr::Sender::State::Complete);
    }
    const auto* started = last<TransferStarted>(ev);
    ASSERT_TRUE(started && started->receiver);

    // A second pull that the user cancels: the agent's sender learns it.
    const auto id2 = tr::TransferId::random();
    ASSERT_TRUE(c.pullTransfer(id2, root));
    EXPECT_EQ(c.pullTransfer(id2, root).error().code, ErrorCode::AlreadyExists);
    ASSERT_TRUE(c.cancelTransfer(id2));
    EXPECT_EQ(c.cancelTransfer(id2).error().code, ErrorCode::NotFound);
    ASSERT_TRUE(pump(c, ev, [&] {
        for (auto& e : ev)
            if (auto* f = std::get_if<TransferFinished>(&e); f && f->id == id2)
                return !f->ok && f->error == "cancelled";
        return false;
    }));
    c.stop();
    ::close(main);
}
