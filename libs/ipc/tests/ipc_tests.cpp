#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <thread>

#include "core_api.pb.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/client.h"
#include "remotewm/ipc/connection.h"
#include "remotewm/ipc/fd_passing.h"
#include "remotewm/ipc/framing.h"
#include "remotewm/ipc/paths.h"
#include "remotewm/ipc/server.h"
#include "worker_control.pb.h"

using namespace remotewm;
using namespace remotewm::ipc;

namespace {

bool spinUntil(const std::function<bool()>& pred, int timeoutMs = 3000) {
    QElapsedTimer t;
    t.start();
    while (!pred()) {
        if (t.elapsed() > timeoutMs)
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    return true;
}

struct Fixture : ::testing::Test {
    QTemporaryDir tmp;
    QString sock() const { return tmp.path() + "/remotewm/core.sock"; }
};

v1::ClientToCore makeInvoke(std::uint64_t id, const std::string& cmd) {
    v1::ClientToCore m;
    m.set_request_id(id);
    m.mutable_invoke_command()->set_command_id(cmd);
    (*m.mutable_invoke_command()->mutable_args())["endpoint"] = "mac-mini";
    return m;
}

}  // namespace

TEST(Framing, RoundTripByteByByteAndCoalesced) {
    const auto a = makeInvoke(1, "session.connect");
    const auto b = makeInvoke(2, "security.shield");
    auto fa = encodeFrame(a);
    auto fb = encodeFrame(b);
    ASSERT_TRUE(fa && fb);
    EXPECT_EQ(static_cast<unsigned char>(fa->at(0)), a.ByteSizeLong());  // LE length
    EXPECT_EQ(fa->at(3), 0);

    FrameDecoder d;
    const QByteArray all = *fa + *fb;
    for (qsizetype i = 0; i < all.size(); ++i)
        ASSERT_TRUE(d.feed(all.constData() + i, 1));
    ASSERT_TRUE(d.hasFrame());
    auto pa = parseMessage<v1::ClientToCore>(d.takeFrame());
    auto pb = parseMessage<v1::ClientToCore>(d.takeFrame());
    EXPECT_FALSE(d.hasFrame());
    ASSERT_TRUE(pa && pb);
    EXPECT_EQ(pa->request_id(), 1u);
    EXPECT_EQ(pa->invoke_command().command_id(), "session.connect");
    EXPECT_EQ(pa->invoke_command().args().at("endpoint"), "mac-mini");
    EXPECT_EQ(pb->invoke_command().command_id(), "security.shield");

    FrameDecoder d2;
    ASSERT_TRUE(d2.feed(all));
    EXPECT_TRUE(d2.hasFrame());
    d2.takeFrame();
    EXPECT_TRUE(d2.hasFrame());
}

TEST(Framing, OversizeRejected) {
    FrameDecoder d(16);
    const char hdr[4] = {17, 0, 0, 0};
    auto s = d.feed(hdr, 4);
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().code, ErrorCode::ResourceExhausted);
    EXPECT_TRUE(d.failed());
    EXPECT_FALSE(d.feed(hdr, 1));  // poisoned

    const char huge[4] = {char(0xff), char(0xff), char(0xff), char(0xff)};
    FrameDecoder d2;
    EXPECT_FALSE(d2.feed(huge, 4));

    auto big = makeInvoke(1, std::string(64, 'x'));
    auto enc = encodeFrame(big, 16);
    ASSERT_FALSE(enc);
    EXPECT_EQ(enc.error().code, ErrorCode::ResourceExhausted);

    FrameDecoder exact(4);
    const char ok[8] = {4, 0, 0, 0, 1, 2, 3, 4};
    EXPECT_TRUE(exact.feed(ok, 8));
    EXPECT_EQ(exact.takeFrame().size(), 4);
}

TEST(Framing, MalformedProtobufRejected) {
    const QByteArray junk("\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01", 12);
    auto p = parseMessage<v1::ClientToCore>(junk);
    ASSERT_FALSE(p);
    EXPECT_EQ(p.error().code, ErrorCode::ProtocolError);
    // truncated length-delimited field
    const QByteArray trunc("\x52\x7f\x01", 3);
    EXPECT_FALSE(parseMessage<v1::ClientToCore>(trunc));
}

TEST(Auth, TokensAndNegotiation) {
    auto t1 = generateToken();
    auto t2 = generateToken();
    ASSERT_TRUE(t1 && t2);
    EXPECT_EQ(t1->size(), kTokenBytes);
    EXPECT_NE(*t1, *t2);
    EXPECT_FALSE(generateToken(0));

    EXPECT_TRUE(constantTimeEqual(*t1, *t1));
    EXPECT_FALSE(constantTimeEqual(*t1, *t2));
    EXPECT_FALSE(constantTimeEqual(*t1, t1->substr(0, 31)));
    EXPECT_FALSE(constantTimeEqual(t1->substr(0, 31), *t1));
    EXPECT_FALSE(constantTimeEqual("", ""));
    EXPECT_FALSE(constantTimeEqual("abab", "ab"));

    EXPECT_EQ(negotiateVersion(1, 3, 1, 2).value(), 2u);
    EXPECT_EQ(negotiateVersion(0, 1).value(), 1u);
    EXPECT_EQ(negotiateVersion(2, 3, 1, 1).error().code, ErrorCode::Unsupported);
    EXPECT_FALSE(negotiateVersion(0, 0));
}

TEST(Auth, WorkerHelloTokenMismatchRejected) {
    const auto token = generateToken().value();
    const auto session = SessionId::generate();
    v1::WorkerHello hello;
    hello.set_schema_version(kSchemaVersion);
    hello.set_min_schema_version(kMinSchemaVersion);
    hello.set_session_id(session.value.toBytes());
    hello.set_token(token);
    EXPECT_EQ(verifyWorkerHello(hello, token, session).value(), kSchemaVersion);

    auto bad = token;
    bad[5] = static_cast<char>(bad[5] ^ 1);
    hello.set_token(bad);
    auto r = verifyWorkerHello(hello, token, session);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::Unauthenticated);

    hello.set_token(token);
    EXPECT_EQ(verifyWorkerHello(hello, token, SessionId::generate()).error().code, ErrorCode::Unauthenticated);
    hello.clear_token();
    EXPECT_FALSE(verifyWorkerHello(hello, "", session));  // empty token never authenticates

    hello.set_token(token);
    hello.set_schema_version(99);
    hello.set_min_schema_version(98);
    EXPECT_EQ(verifyWorkerHello(hello, token, session).error().code, ErrorCode::Unsupported);

    v1::Hello ch;
    ch.set_schema_version(1);
    EXPECT_TRUE(verifyClientHello(ch));
    EXPECT_EQ(verifyClientHello(ch, token).error().code, ErrorCode::Unauthenticated);
}

TEST_F(Fixture, EndToEndRoundTripPermissionsAndPeerUid) {
    Server server;
    ASSERT_TRUE(server.listen(sock()));
    struct stat st{};
    ASSERT_EQ(::stat(QFile::encodeName(sock()).constData(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    ASSERT_EQ(::stat(QFile::encodeName(tmp.path() + "/remotewm").constData(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0700u);

    Connection* serverSide = nullptr;
    std::vector<v1::ClientToCore> got;
    QObject::connect(&server, &Server::newConnection, [&](Connection* c) {
        serverSide = c;
        c->onMessage<v1::ClientToCore>(c, [&got, c](const v1::ClientToCore& m) {
            got.push_back(m);
            v1::CoreToClient reply;
            reply.mutable_response()->set_request_id(m.request_id());
            reply.mutable_response()->mutable_invoke_command()->set_accepted(true);
            EXPECT_TRUE(c->send(reply));
        });
    });

    Client client(sock());
    std::vector<QByteArray> replies;
    QObject::connect(&client, &Client::messageReceived, [&](const QByteArray& p) { replies.push_back(p); });
    client.start();
    ASSERT_TRUE(spinUntil([&] { return client.isConnected() && serverSide; }));

    auto cred = serverSide->peerCredentials();
    ASSERT_TRUE(cred);
    EXPECT_EQ(cred->uid, static_cast<std::uint32_t>(::getuid()));
    EXPECT_EQ(cred->pid, static_cast<std::int32_t>(::getpid()));
    EXPECT_TRUE(serverSide->peerIsSameUser());
    EXPECT_TRUE(client.connection()->peerIsSameUser());

    for (std::uint64_t i = 1; i <= 50; ++i)
        ASSERT_TRUE(client.send(makeInvoke(i, "tile.focus.slot")));
    ASSERT_TRUE(spinUntil([&] { return replies.size() == 50; }));
    ASSERT_EQ(got.size(), 50u);
    EXPECT_EQ(got[49].request_id(), 50u);
    auto last = parseMessage<v1::CoreToClient>(replies.back());
    ASSERT_TRUE(last);
    EXPECT_EQ(last->response().request_id(), 50u);
    EXPECT_TRUE(last->response().invoke_command().accepted());
}

TEST_F(Fixture, OtherUidPeerRejected) {
    Server server;
    server.setAllowedUid(static_cast<std::uint32_t>(::getuid()) + 1);  // simulate foreign peer
    ASSERT_TRUE(server.listen(sock()));
    int accepted = 0, rejected = 0;
    quint32 rejectedUid = 0;
    QObject::connect(&server, &Server::newConnection, [&](Connection*) { ++accepted; });
    QObject::connect(&server, &Server::peerRejected, [&](quint32 uid, qint32) {
        ++rejected;
        rejectedUid = uid;
    });
    QLocalSocket raw;
    raw.connectToServer(sock());
    ASSERT_TRUE(raw.waitForConnected(1000));
    ASSERT_TRUE(spinUntil([&] { return rejected == 1 && raw.state() == QLocalSocket::UnconnectedState; }));
    EXPECT_EQ(accepted, 0);
    EXPECT_EQ(rejectedUid, static_cast<quint32>(::getuid()));
}

TEST_F(Fixture, OversizeFrameDisconnectsPeer) {
    Server server;
    server.setMaxMessageBytes(1024);
    ASSERT_TRUE(server.listen(sock()));
    Connection* serverSide = nullptr;
    int messages = 0, errors = 0;
    bool gone = false;
    QObject::connect(&server, &Server::newConnection, [&](Connection* c) {
        serverSide = c;
        QObject::connect(c, &Connection::messageReceived, [&] { ++messages; });
        QObject::connect(c, &Connection::protocolError, [&] { ++errors; });
        QObject::connect(c, &Connection::disconnected, [&] { gone = true; });
    });
    QLocalSocket raw;
    raw.connectToServer(sock());
    ASSERT_TRUE(raw.waitForConnected(1000));
    const char hdr[4] = {1, 4, 0, 0};  // 1025 bytes
    raw.write(hdr, 4);
    raw.write(QByteArray(64, 'a'));
    ASSERT_TRUE(spinUntil([&] { return gone && raw.state() == QLocalSocket::UnconnectedState; }));
    EXPECT_EQ(errors, 1);
    EXPECT_EQ(messages, 0);
    EXPECT_FALSE(serverSide->isOpen());
    EXPECT_EQ(serverSide->send(makeInvoke(1, "x")).error().code, ErrorCode::Unavailable);

    // Sender side refuses to emit oversize messages at all.
    Client client(sock());
    client.setMaxMessageBytes(32);
    ASSERT_TRUE(client.connectBlocking());
    EXPECT_EQ(client.send(makeInvoke(1, std::string(100, 'x'))).error().code, ErrorCode::ResourceExhausted);
    EXPECT_TRUE(client.isConnected());
}

TEST_F(Fixture, MalformedPayloadDisconnectsPeer) {
    Server server;
    ASSERT_TRUE(server.listen(sock()));
    int handled = 0, errors = 0;
    bool gone = false;
    QObject::connect(&server, &Server::newConnection, [&](Connection* c) {
        c->onMessage<v1::ClientToCore>(c, [&](const v1::ClientToCore&) { ++handled; });
        QObject::connect(c, &Connection::protocolError, [&] { ++errors; });
        QObject::connect(c, &Connection::disconnected, [&] { gone = true; });
    });
    Client client(sock());
    client.setAutoReconnect(false);
    ASSERT_TRUE(client.connectBlocking());
    ASSERT_TRUE(client.connection()->sendPayload(makeInvoke(7, "ok").SerializeAsString().c_str()));
    ASSERT_TRUE(client.connection()->sendPayload(QByteArray("\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01", 12)));
    ASSERT_TRUE(client.connection()->sendPayload(QByteArray::fromStdString(makeInvoke(8, "late").SerializeAsString())));
    ASSERT_TRUE(spinUntil([&] { return gone && !client.isConnected(); }));
    EXPECT_EQ(errors, 1);
    EXPECT_LE(handled, 1);  // nothing after the malformed frame is delivered
}

TEST_F(Fixture, BlockingCallSkipsUnrelatedMessages) {
    Server server;
    ASSERT_TRUE(server.listen(sock()));
    QObject::connect(&server, &Server::newConnection, [&](Connection* c) {
        c->onMessage<v1::ClientToCore>(c, [c](const v1::ClientToCore& m) {
            v1::CoreToClient ev;
            ev.mutable_event()->set_sequence(1);
            ev.mutable_event()->mutable_shield_changed()->set_shield_active(true);
            c->send(ev);
            v1::CoreToClient reply;
            reply.mutable_response()->set_request_id(m.request_id());
            reply.mutable_response()->mutable_get_status()->set_core_version("test");
            c->send(reply);
        });
    });
    // The server lives in this thread, so drive it from a helper thread-less pump:
    // call() blocks on the socket only, therefore run the client in another thread.
    std::atomic<bool> done{false};
    Result<v1::CoreToClient> result = fail(ErrorCode::Unknown);
    int deferred = 0;
    std::thread th([&] {
        Client client(sock());
        QObject::connect(&client, &Client::messageReceived, [&] { ++deferred; });
        v1::ClientToCore req;
        req.set_request_id(42);
        req.mutable_get_status();
        result = client.call<v1::CoreToClient>(
            req, 3000, [](const v1::CoreToClient& m) { return m.has_response() && m.response().request_id() == 42; });
        // timeout path
        v1::ClientToCore silent;  // server replies to everything, so use a matcher that never accepts
        auto t = client.call<v1::CoreToClient>(req, 200, [](const v1::CoreToClient&) { return false; });
        EXPECT_EQ(t.error().code, ErrorCode::Timeout);
        done = true;
    });
    EXPECT_TRUE(spinUntil([&] { return done.load(); }, 8000));
    th.join();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->response().get_status().core_version(), "test");
    EXPECT_GE(deferred, 1);  // the unsolicited StateEvent was re-emitted, not lost
}

TEST_F(Fixture, StaleSocketCleanedAndLiveSocketRespected) {
    // Create a stale socket file: bind without listen, then close.
    ASSERT_TRUE(ensurePrivateDir(tmp.path() + "/remotewm"));
    const QByteArray p = QFile::encodeName(sock());
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, p.constData(), sizeof(addr.sun_path) - 1);
    ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ::close(fd);
    ASSERT_TRUE(QFile::exists(sock()));

    Server first;
    ASSERT_TRUE(first.listen(sock()));

    // A second server must not steal a live socket. The probe needs `first` to accept,
    // which the kernel backlog does without our event loop.
    Server second;
    auto s = second.listen(sock());
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().code, ErrorCode::AlreadyExists);

    first.close();
    EXPECT_FALSE(QFile::exists(sock()));

    Server relative;
    EXPECT_EQ(relative.listen("relative.sock").error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(relative.listen(tmp.path() + "/" + QString(200, 'a')).error().code, ErrorCode::InvalidArgument);
}

TEST_F(Fixture, ClientReconnectsAfterServerRestart) {
    auto server = std::make_unique<Server>();
    ASSERT_TRUE(server->listen(sock()));
    int serverMessages = 0;
    auto hook = [&](Server* s) {
        QObject::connect(s, &Server::newConnection, [&](Connection* c) {
            QObject::connect(c, &Connection::messageReceived, [&] { ++serverMessages; });
        });
    };
    hook(server.get());

    Client client(sock());
    client.setAutoReconnect(true, 20, 200);
    int connects = 0, disconnects = 0;
    QObject::connect(&client, &Client::connected, [&] { ++connects; });
    QObject::connect(&client, &Client::disconnected, [&] { ++disconnects; });
    client.start();
    ASSERT_TRUE(spinUntil([&] { return connects == 1; }));
    ASSERT_TRUE(client.send(makeInvoke(1, "a")));
    ASSERT_TRUE(spinUntil([&] { return serverMessages == 1; }));

    server.reset();  // closes listener and all connections
    ASSERT_TRUE(spinUntil([&] { return disconnects == 1; }));
    EXPECT_FALSE(client.isConnected());
    EXPECT_EQ(client.send(makeInvoke(2, "b")).error().code, ErrorCode::Unavailable);
    spinUntil([] { return false; }, 150);  // a few failed attempts while the server is down

    server = std::make_unique<Server>();
    ASSERT_TRUE(server->listen(sock()));
    hook(server.get());
    ASSERT_TRUE(spinUntil([&] { return connects == 2; }, 5000));
    ASSERT_TRUE(client.send(makeInvoke(3, "c")));
    ASSERT_TRUE(spinUntil([&] { return serverMessages == 2; }));

    client.stop();
    EXPECT_EQ(disconnects, 2);
}

TEST(FdPassing, PipeFdCrossesSocketPair) {
    auto pair = makeSocketPair();
    ASSERT_TRUE(pair);
    int pipefd[2];
    ASSERT_EQ(::pipe(pipefd), 0);
    ASSERT_TRUE(sendFd(pair->first, pipefd[0]));
    ::close(pipefd[0]);  // the receiver now holds the only read end

    auto got = recvFd(pair->second, 1000);
    ASSERT_TRUE(got);
    EXPECT_NE(*got, pipefd[0] < 0 ? -1 : -2);
    const char secret[] = "one-shot";
    ASSERT_EQ(::write(pipefd[1], secret, sizeof(secret)), static_cast<ssize_t>(sizeof(secret)));
    ::close(pipefd[1]);
    char buf[32] = {};
    EXPECT_EQ(::read(*got, buf, sizeof(buf)), static_cast<ssize_t>(sizeof(secret)));
    EXPECT_STREQ(buf, secret);
    EXPECT_EQ(::read(*got, buf, sizeof(buf)), 0);  // EOF: one-shot
    ::close(*got);

    // No fd pending: timeout. Plain bytes without an fd: protocol error. Closed peer: unavailable.
    EXPECT_EQ(recvFd(pair->second, 50).error().code, ErrorCode::Timeout);
    ASSERT_EQ(::write(pair->first, "F", 1), 1);
    EXPECT_EQ(recvFd(pair->second, 1000).error().code, ErrorCode::ProtocolError);
    ::close(pair->first);
    EXPECT_EQ(recvFd(pair->second, 1000).error().code, ErrorCode::Unavailable);
    ::close(pair->second);
    EXPECT_FALSE(sendFd(-1, 0));
}

// ─────────────────────────────── fd-carrying messages (SCM_RIGHTS) ───────────────────────────────

namespace {

int openFdCount() {
    int n = 0;
    for (int fd = 0; fd < 4096; ++fd)
        if (::fcntl(fd, F_GETFD) != -1)
            ++n;
    return n;
}

void settle() {
    for (int i = 0; i < 5; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
}

// Read end of a pipe pre-loaded with `token` (write end already closed): an fd whose identity the
// receiver can verify by reading it to EOF.
int tokenFd(const std::string& token) {
    int p[2];
    if (::pipe2(p, O_CLOEXEC) != 0)
        return -1;
    EXPECT_EQ(::write(p[1], token.data(), token.size()), static_cast<ssize_t>(token.size()));
    ::close(p[1]);
    return p[0];
}

// Consumes fd.
std::string readToken(int fd) {
    if (fd < 0)
        return "<bad fd>";
    std::string out;
    char buf[128];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
}

std::string tokenFor(char side, std::uint64_t id, std::size_t index) {
    return std::string(1, side) + ":" + std::to_string(id) + ":" + std::to_string(index);
}

std::size_t fdCountFor(std::uint64_t id) {
    return static_cast<std::size_t>(id % 5);
}  // 0..4
std::size_t paddingFor(std::uint64_t id) {
    if (id % 23 == 0)
        return 700 * 1024;  // far beyond the socket buffer: forces partial writes
    if (id % 7 == 0)
        return 90 * 1024;
    return id % 64;
}

// Sends message `id` with its deterministic set of descriptors; false if the connection refused.
template <typename Sender>
bool sendTagged(Sender& sender, char side, std::uint64_t id) {
    int fds[kMaxFdsPerMessage];
    const std::size_t n = fdCountFor(id);
    for (std::size_t i = 0; i < n; ++i)
        fds[i] = tokenFd(tokenFor(side, id, i));
    const auto m = makeInvoke(id, std::string(paddingFor(id), 'p'));
    const bool ok =
        n == 0 && id % 2 ? sender.send(m).has_value() : sender.sendWithFds(m, std::span<const int>(fds, n)).has_value();
    for (std::size_t i = 0; i < n; ++i)
        ::close(fds[i]);  // the connection holds its own duplicates
    return ok;
}

struct TaggedReceiver {
    char side;
    std::uint64_t next = 1;
    int errors = 0;
    void operator()(const v1::ClientToCore& m, ReceivedFds& fds) {
        if (m.request_id() != next)
            ++errors;  // strictly in order, nothing lost or duplicated
        next = m.request_id() + 1;
        if (m.invoke_command().command_id().size() != paddingFor(m.request_id()))
            ++errors;
        if (fds.size() != fdCountFor(m.request_id()))
            ++errors;
        for (std::size_t i = 0; i < fds.size(); ++i) {
            if (i % 2 == 1 && m.request_id() % 3 == 0)
                continue;  // leave some unclaimed on purpose
            if (readToken(fds.take(i)) != tokenFor(side, m.request_id(), i))
                ++errors;
        }
    }
};

// A Connection on one end of a socketpair; the test plays a raw (possibly hostile) peer on `raw`.
struct RawPeer {
    int raw = -1;
    std::unique_ptr<Connection> conn;
    int messages = 0, errors = 0, disconnects = 0;
    std::vector<std::size_t> fdCounts;
    std::vector<std::string> tokens;

    RawPeer() {
        auto pair = makeSocketPair();
        EXPECT_TRUE(pair);
        raw = pair->second;
        auto* s = new QLocalSocket;
        EXPECT_TRUE(s->setSocketDescriptor(pair->first));  // Qt owns pair->first from here
        conn = std::make_unique<Connection>(s);
        EXPECT_TRUE(conn->isOpen());
        QObject::connect(conn.get(), &Connection::messageReceived, [this](const QByteArray&) {
            ++messages;
            ReceivedFds fds = conn->takeReceivedFds();
            fdCounts.push_back(fds.size());
            for (std::size_t i = 0; i < fds.size(); ++i)
                tokens.push_back(readToken(fds.take(i)));
        });
        QObject::connect(conn.get(), &Connection::protocolError, [this] { ++errors; });
        QObject::connect(conn.get(), &Connection::disconnected, [this] { ++disconnects; });
    }
    ~RawPeer() { closeRaw(); }
    void closeRaw() {
        if (raw >= 0)
            ::close(raw);
        raw = -1;
    }
    // One sendmsg: `bytes` with `fds` attached. Returns bytes written.
    ssize_t rawSend(const QByteArray& bytes, const std::vector<int>& fds = {}) {
        iovec iov{const_cast<char*>(bytes.constData()), static_cast<std::size_t>(bytes.size())};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        std::vector<char> control(CMSG_SPACE(sizeof(int) * 16), 0);
        if (!fds.empty()) {
            msg.msg_control = control.data();
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * fds.size());
            cmsghdr* c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
            std::memcpy(CMSG_DATA(c), fds.data(), sizeof(int) * fds.size());
        }
        return ::sendmsg(raw, &msg, MSG_NOSIGNAL);
    }
};

QByteArray rawFrame(std::uint64_t id, std::size_t declaredFds, const std::string& cmd = "x") {
    auto f = encodeFrame(makeInvoke(id, cmd), kDefaultMaxMessageBytes, declaredFds);
    EXPECT_TRUE(f);
    return *f;
}

std::vector<int> tokenFds(std::size_t n, const std::string& prefix) {
    std::vector<int> v;
    for (std::size_t i = 0; i < n; ++i)
        v.push_back(tokenFd(prefix + std::to_string(i)));
    return v;
}
void closeAll(const std::vector<int>& v) {
    for (int fd : v)
        ::close(fd);
}

}  // namespace

TEST(Framing, FdCountInHeader) {
    const auto plain = encodeFrame(makeInvoke(1, "a"));
    const auto with3 = encodeFrame(makeInvoke(1, "a"), kDefaultMaxMessageBytes, 3);
    ASSERT_TRUE(plain && with3);
    EXPECT_EQ(plain->mid(0, 3), with3->mid(0, 3));
    EXPECT_EQ(static_cast<unsigned char>(plain->at(3)), 0u);       // fd-less frames: unchanged wire format
    EXPECT_EQ(static_cast<unsigned char>(with3->at(3)), 3u << 5);  // bits 29..31
    EXPECT_EQ(encodeFrame(makeInvoke(1, "a"), kDefaultMaxMessageBytes, 5).error().code, ErrorCode::InvalidArgument);

    FrameDecoder d;
    EXPECT_EQ(d.partialFdAllowance(), 0u);
    ASSERT_TRUE(d.feed(with3->constData(), 2));
    EXPECT_EQ(d.partialFdAllowance(), kMaxFdsPerMessage);  // header incomplete: count unknown
    ASSERT_TRUE(d.feed(with3->constData() + 2, 3));
    EXPECT_EQ(d.partialFdAllowance(), 3u);
    ASSERT_TRUE(d.feed(with3->constData() + 5, static_cast<std::size_t>(with3->size() - 5)));
    ASSERT_TRUE(d.hasFrame());
    EXPECT_EQ(d.nextFrameFdCount(), 3u);
    EXPECT_TRUE(parseMessage<v1::ClientToCore>(d.takeFrame()));
    EXPECT_EQ(d.partialFdAllowance(), 0u);

    // 5, 6 and 7 descriptors are never valid, whatever the length says.
    for (unsigned n = 5; n <= 7; ++n) {
        FrameDecoder bad;
        const char hdr[4] = {1, 0, 0, static_cast<char>(n << 5)};
        const auto st = bad.feed(hdr, 4);
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::ProtocolError);
        EXPECT_TRUE(bad.failed());
    }
    FrameDecoder clamp(0xFFFFFFFFu);
    EXPECT_EQ(clamp.maxMessageBytes(), kMaxFrameBytes);
}

TEST_F(Fixture, FdsInterleavedBothDirectionsUnderLoad) {
    {  // warm-up so lazily created Qt descriptors do not count as leaks
        Server w;
        ASSERT_TRUE(w.listen(sock()));
        Client c(sock());
        ASSERT_TRUE(c.connectBlocking());
        settle();
    }
    settle();
    const int before = openFdCount();
    {
        Server server;
        ASSERT_TRUE(server.listen(sock()));
        Connection* serverSide = nullptr;
        TaggedReceiver atServer{'c'}, atClient{'s'};
        QObject::connect(&server, &Server::newConnection, [&](Connection* c) {
            serverSide = c;
            c->onMessageWithFds<v1::ClientToCore>(c, std::ref(atServer));
        });
        Client client(sock());
        client.setAutoReconnect(false);
        // Client-side consumers typically hang off Client::messageReceived.
        QObject::connect(&client, &Client::messageReceived, [&](const QByteArray& payload) {
            ReceivedFds fds = client.takeReceivedFds();
            auto m = parseMessage<v1::ClientToCore>(payload);
            ASSERT_TRUE(m);
            atClient(*m, fds);
        });
        client.start();
        ASSERT_TRUE(spinUntil([&] { return client.isConnected() && serverSide; }));

        const std::uint64_t total = 600;
        std::uint64_t sentC = 0, sentS = 0;
        std::size_t maxBacklog = 0;
        ASSERT_TRUE(spinUntil(
            [&] {
                // Keep both directions saturated, but bounded (queued frames hold duplicated fds).
                for (int burst = 0; burst < 40; ++burst) {
                    if (sentC < total && client.connection()->bytesToWrite() < (1u << 20)) {
                        EXPECT_TRUE(sendTagged(client, 'c', ++sentC));
                    }
                    if (sentS < total && serverSide->bytesToWrite() < (1u << 20)) {
                        EXPECT_TRUE(sendTagged(*serverSide, 's', ++sentS));
                    }
                }
                maxBacklog = std::max({maxBacklog, client.connection()->bytesToWrite(), serverSide->bytesToWrite()});
                return atServer.next == total + 1 && atClient.next == total + 1;
            },
            60000));
        EXPECT_EQ(atServer.errors, 0);
        EXPECT_EQ(atClient.errors, 0);
        EXPECT_GT(maxBacklog, 0u) << "the test must exercise partial writes / the write notifier";
        EXPECT_TRUE(client.isConnected());
        EXPECT_TRUE(serverSide->isOpen());
        EXPECT_EQ(client.connection()->bytesToWrite(), 0u);
        client.stop();
        settle();
    }
    settle();
    EXPECT_EQ(openFdCount(), before) << "descriptor leak";
}

TEST(FdTransport, PartialWriteCarriesFdsOnceAndInOrder) {
    settle();
    const int before = openFdCount();
    {
        RawPeer peer;  // the raw end is read manually: nothing drains it until we say so
        const auto fdsA = tokenFds(2, "A");
        const auto fdsB = tokenFds(1, "B");
        const std::string big(3 * 1024 * 1024, 'z');
        ASSERT_TRUE(peer.conn->sendWithFds(makeInvoke(1, big), fdsA));
        const std::uint64_t wipedBefore = Connection::sensitiveBytesWiped();
        ASSERT_TRUE(peer.conn->sendSensitive(makeInvoke(2, "secret-bearing"), fdsB));
        ASSERT_TRUE(peer.conn->send(makeInvoke(3, "plain")));
        closeAll(fdsA);
        closeAll(fdsB);
        EXPECT_GT(peer.conn->bytesToWrite(), 2u * 1024 * 1024) << "first frame must be partially written";
        EXPECT_FALSE(peer.conn->flush(50)) << "nobody is reading: flush must time out, not spin or lose data";

        // Drain the raw side with recvmsg, noting at which stream offset descriptors show up.
        FrameDecoder dec;
        std::vector<std::pair<std::size_t, int>> arrivals;  // (stream offset of the read, fd)
        std::size_t offset = 0;
        std::vector<v1::ClientToCore> got;
        std::vector<char> buf(256 * 1024);
        ASSERT_TRUE(spinUntil(
            [&] {
                for (;;) {
                    iovec iov{buf.data(), buf.size()};
                    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 8)];
                    msghdr msg{};
                    msg.msg_iov = &iov;
                    msg.msg_iovlen = 1;
                    msg.msg_control = control;
                    msg.msg_controllen = sizeof(control);
                    const ssize_t n = ::recvmsg(peer.raw, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
                    if (n <= 0)
                        break;
                    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
                        const std::size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                        for (std::size_t i = 0; i < count; ++i) {
                            int fd;
                            std::memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                            arrivals.emplace_back(offset, fd);
                        }
                    }
                    EXPECT_TRUE(dec.feed(buf.data(), static_cast<std::size_t>(n)));
                    offset += static_cast<std::size_t>(n);
                    while (dec.hasFrame()) {
                        const std::size_t declared = dec.nextFrameFdCount();
                        auto m = parseMessage<v1::ClientToCore>(dec.takeFrame());
                        EXPECT_TRUE(m);
                        EXPECT_EQ(declared, m->request_id() == 1 ? 2u : (m->request_id() == 2 ? 1u : 0u));
                        got.push_back(*m);
                    }
                }
                return got.size() == 3;
            },
            20000));
        EXPECT_EQ(got[0].invoke_command().command_id().size(), big.size());
        EXPECT_EQ(got[1].invoke_command().command_id(), "secret-bearing");
        EXPECT_EQ(got[2].invoke_command().command_id(), "plain");
        // Exactly three descriptors, each sent once: two with the very first byte of frame 1, one
        // with the first byte of frame 2 (which starts right after frame 1).
        ASSERT_EQ(arrivals.size(), 3u);
        EXPECT_EQ(arrivals[0].first, 0u);
        EXPECT_EQ(arrivals[1].first, 0u);
        const std::size_t frame1 = kFrameHeaderBytes + makeInvoke(1, big).ByteSizeLong();
        EXPECT_LE(arrivals[2].first, frame1);
        EXPECT_EQ(readToken(arrivals[0].second), "A0");
        EXPECT_EQ(readToken(arrivals[1].second), "A1");
        EXPECT_EQ(readToken(arrivals[2].second), "B0");
        EXPECT_EQ(peer.conn->bytesToWrite(), 0u);
        EXPECT_TRUE(peer.conn->flush(100));
        // The sensitive frame's buffer was zeroised when its last byte was written (not before:
        // it was still queued behind the big frame while we checked the backlog above).
        EXPECT_EQ(Connection::sensitiveBytesWiped() - wipedBefore,
                  kFrameHeaderBytes + makeInvoke(2, "secret-bearing").ByteSizeLong());

        // ...and when the connection is dropped with the frame still queued.
        ASSERT_TRUE(peer.conn->send(makeInvoke(4, big)));
        ASSERT_TRUE(peer.conn->sendSensitive(makeInvoke(5, "never written")));
        const std::uint64_t mid = Connection::sensitiveBytesWiped();
        peer.conn.reset();
        EXPECT_EQ(Connection::sensitiveBytesWiped() - mid,
                  kFrameHeaderBytes + makeInvoke(5, "never written").ByteSizeLong());
    }
    settle();
    EXPECT_EQ(openFdCount(), before) << "descriptor leak";
}

TEST(FdTransport, FdCountCapAndInvalidDescriptors) {
    settle();
    const int before = openFdCount();
    {
        RawPeer peer;
        const auto five = tokenFds(5, "x");
        EXPECT_EQ(peer.conn->sendWithFds(makeInvoke(1, "five"), five).error().code, ErrorCode::InvalidArgument);
        const int bad[2] = {five[0], -1};
        EXPECT_EQ(peer.conn->sendWithFds(makeInvoke(1, "bad"), bad).error().code, ErrorCode::InvalidArgument);
        int closedFd = ::dup(five[1]);
        ::close(closedFd);
        const int stale[3] = {closedFd, five[0], five[1]};  // first, before a duplicate can reuse the number
        EXPECT_EQ(peer.conn->sendWithFds(makeInvoke(1, "stale"), stale).error().code, ErrorCode::InvalidArgument);
        EXPECT_EQ(peer.conn->bytesToWrite(), 0u);
        EXPECT_TRUE(peer.conn->isOpen());  // refused locally, nothing was sent
        pollfd p{peer.raw, POLLIN, 0};
        EXPECT_EQ(::poll(&p, 1, 20), 0);

        // Exactly the cap is fine.
        ASSERT_TRUE(peer.conn->sendWithFds(makeInvoke(2, "four"), std::span<const int>(five.data(), 4)));
        closeAll(five);
        ASSERT_TRUE(peer.conn->flush(1000));
    }
    auto expectRejected = [](const char* what, const std::function<void(RawPeer&)>& attack) {
        SCOPED_TRACE(what);
        RawPeer peer;
        attack(peer);
        EXPECT_TRUE(spinUntil([&] { return peer.disconnects == 1; }));
        EXPECT_EQ(peer.errors, 1);
        EXPECT_EQ(peer.messages, 0);
        EXPECT_FALSE(peer.conn->isOpen());
        char c;
        EXPECT_TRUE(spinUntil([&] { return ::recv(peer.raw, &c, 1, MSG_DONTWAIT) == 0; })) << "socket not closed";
    };
    expectRejected("five descriptors attached (header honest about it is impossible)", [](RawPeer& p) {
        const auto fds = tokenFds(5, "x");
        EXPECT_GT(p.rawSend(rawFrame(1, 4), fds), 0);
        closeAll(fds);
    });
    expectRejected("header declares five descriptors", [](RawPeer& p) {
        QByteArray f = rawFrame(1, 0);
        f[3] = static_cast<char>(5 << 5);
        EXPECT_GT(p.rawSend(f), 0);
    });
    expectRejected("header declares a descriptor, none attached",
                   [](RawPeer& p) { EXPECT_GT(p.rawSend(rawFrame(1, 1)), 0); });
    expectRejected("header declares two descriptors, one attached", [](RawPeer& p) {
        const auto fds = tokenFds(1, "x");
        EXPECT_GT(p.rawSend(rawFrame(1, 2), fds), 0);
        closeAll(fds);
    });
    expectRejected("descriptor attached to a frame that declares none", [](RawPeer& p) {
        const auto fds = tokenFds(1, "x");
        EXPECT_GT(p.rawSend(rawFrame(1, 0), fds), 0);
        closeAll(fds);
    });
    expectRejected("more descriptors than the pending frame declares", [](RawPeer& p) {
        const auto fds = tokenFds(3, "x");
        const QByteArray f = rawFrame(1, 1);
        EXPECT_GT(p.rawSend(f.left(6), fds), 0);  // header complete, frame incomplete
        closeAll(fds);
    });
    expectRejected("descriptors attached in the middle of a frame", [](RawPeer& p) {
        const auto fds = tokenFds(1, "x");
        const QByteArray f = rawFrame(1, 0);
        EXPECT_GT(p.rawSend(f.left(6)), 0);
        EXPECT_GT(p.rawSend(f.mid(6), fds), 0);
        closeAll(fds);
    });
    settle();
    EXPECT_EQ(openFdCount(), before) << "descriptor leak";
}

TEST(FdTransport, RawPeerSplitFramesAndPeerClosingMidMessage) {
    settle();
    const int before = openFdCount();
    {
        // Honest but awkward sender: descriptors on the first byte only, frame dribbled byte-wise,
        // and two fd frames coalesced back to back with a plain one in between.
        RawPeer peer;
        const auto a = tokenFds(2, "a"), b = tokenFds(4, "b");
        const QByteArray fa = rawFrame(1, 2), fplain = rawFrame(2, 0), fb = rawFrame(3, 4);
        ASSERT_EQ(peer.rawSend(fa.left(1), a), 1);
        for (qsizetype i = 1; i < fa.size(); ++i)
            ASSERT_EQ(peer.rawSend(fa.mid(i, 1)), 1);
        ASSERT_GT(peer.rawSend(fplain), 0);
        ASSERT_GT(peer.rawSend(fb, b), 0);
        closeAll(a);
        closeAll(b);
        ASSERT_TRUE(spinUntil([&] { return peer.messages == 3; }));
        EXPECT_EQ(peer.fdCounts, (std::vector<std::size_t>{2, 0, 4}));
        EXPECT_EQ(peer.tokens, (std::vector<std::string>{"a0", "a1", "b0", "b1", "b2", "b3"}));
        EXPECT_EQ(peer.errors, 0);

        // Complete fd frame, then the peer vanishes: the message (with its fds) is still delivered,
        // then the disconnect.
        const auto c = tokenFds(1, "c");
        ASSERT_GT(peer.rawSend(rawFrame(4, 1), c), 0);
        closeAll(c);
        peer.closeRaw();
        ASSERT_TRUE(spinUntil([&] { return peer.disconnects == 1; }));
        EXPECT_EQ(peer.messages, 4);
        EXPECT_EQ(peer.tokens.back(), "c0");
        EXPECT_EQ(peer.errors, 0);
        EXPECT_FALSE(peer.conn->isOpen());
        EXPECT_EQ(peer.conn->send(makeInvoke(9, "late")).error().code, ErrorCode::Unavailable);
    }
    {
        // Peer dies mid-message: header + a few payload bytes with 3 descriptors, then EOF.
        RawPeer peer;
        const auto fds = tokenFds(3, "m");
        const QByteArray f = rawFrame(1, 3, std::string(4096, 'q'));
        ASSERT_EQ(peer.rawSend(f.left(100), fds), 100);
        closeAll(fds);
        ASSERT_TRUE(spinUntil([&] { return peer.conn->socketDescriptor() >= 0; }));
        settle();  // the partial frame (and its descriptors) is now held by the connection
        EXPECT_EQ(peer.messages, 0);
        peer.closeRaw();
        ASSERT_TRUE(spinUntil([&] { return peer.disconnects == 1; }));
        EXPECT_EQ(peer.messages, 0);
        EXPECT_EQ(peer.errors, 0);
    }
    {
        // We die mid-message: queued frames holding duplicated descriptors are dropped with the
        // Connection; so are received-but-undelivered ones.
        RawPeer peer;
        const auto fds = tokenFds(4, "d");
        ASSERT_TRUE(peer.conn->sendWithFds(makeInvoke(1, std::string(2 * 1024 * 1024, 'x')), fds));
        ASSERT_TRUE(peer.conn->sendWithFds(makeInvoke(2, "queued behind"), fds));
        ASSERT_GT(peer.rawSend(rawFrame(7, 4), fds), 0);  // never dispatched: no event loop turn
        closeAll(fds);
        EXPECT_GT(peer.conn->bytesToWrite(), 0u);
        peer.conn.reset();
    }
    {
        // Receiver that never claims: descriptors are closed after the handler returns.
        auto pair = makeSocketPair();
        ASSERT_TRUE(pair);
        auto* s = new QLocalSocket;
        ASSERT_TRUE(s->setSocketDescriptor(pair->first));
        Connection conn(s);
        int seen = 0;
        QObject::connect(&conn, &Connection::messageReceived, [&] { ++seen; });
        RawPeer helper;  // only for rawSend(); retarget it at our pair
        ::close(helper.raw);
        helper.raw = pair->second;
        const auto fds = tokenFds(4, "u");
        for (std::uint64_t i = 0; i < 50; ++i)
            ASSERT_GT(helper.rawSend(rawFrame(i, 4), fds), 0);
        closeAll(fds);
        ASSERT_TRUE(spinUntil([&] { return seen == 50; }));
        EXPECT_TRUE(conn.takeReceivedFds().empty());
    }
    settle();
    EXPECT_EQ(openFdCount(), before) << "descriptor leak";
}

TEST_F(Fixture, BlockingReceiveAndCallKeepDescriptors) {
    settle();
    Server server;
    ASSERT_TRUE(server.listen(sock()));
    QObject::connect(&server, &Server::newConnection, [&](Connection* c) {
        c->onMessage<v1::ClientToCore>(c, [c](const v1::ClientToCore& m) {
            // An unsolicited event carrying a descriptor, then the matching reply carrying another.
            const int ev = tokenFd("event-fd"), rp = tokenFd("reply-fd");
            v1::CoreToClient e;
            e.mutable_event()->set_sequence(m.request_id());
            EXPECT_TRUE(c->sendWithFds(e, std::span<const int>(&ev, 1)));
            v1::CoreToClient reply;
            reply.mutable_response()->set_request_id(m.request_id());
            EXPECT_TRUE(c->sendWithFds(reply, std::span<const int>(&rp, 1)));
            ::close(ev);
            ::close(rp);
        });
    });
    std::atomic<bool> done{false};
    std::string deferredToken, blockingEvent, blockingReply;
    int fdsBefore = -1, fdsAfter = -1;
    bool callOk = false;
    std::thread th([&] {
        {
            Client client(sock());
            QObject::connect(&client, &Client::messageReceived, [&](const QByteArray&) {
                ReceivedFds fds = client.takeReceivedFds();
                if (fds.size() == 1)
                    deferredToken = readToken(fds.take(0));
            });
            v1::ClientToCore req;
            req.set_request_id(42);
            req.mutable_get_status();
            // call(): the event is deferred and replayed WITH its descriptor; the reply's descriptor
            // is not claimable through call() and must simply not leak.
            auto r = client.call<v1::CoreToClient>(req, 3000, [](const v1::CoreToClient& m) {
                return m.has_response() && m.response().request_id() == 42;
            });
            callOk = r.has_value();
            fdsBefore = openFdCount();

            req.set_request_id(43);
            EXPECT_TRUE(client.send(req));
            auto m1 = client.connection()->waitForMessageWithFds(3000);
            auto m2 = client.connection()->waitForMessageWithFds(3000);
            EXPECT_TRUE(m1 && m2);
            if (m1 && m1->fds.size() == 1)
                blockingEvent = readToken(m1->fds.take(0));
            if (m2 && m2->fds.size() == 1)
                blockingReply = readToken(m2->fds.take(0));

            req.set_request_id(44);  // plain waitForMessage(): descriptors dropped, not leaked
            EXPECT_TRUE(client.send(req));
            EXPECT_TRUE(client.connection()->waitForMessage(3000));
            EXPECT_TRUE(client.connection()->waitForMessage(3000));
            EXPECT_EQ(client.connection()->waitForMessage(50).error().code, ErrorCode::Timeout);
            fdsAfter = openFdCount();
        }
        done = true;
    });
    EXPECT_TRUE(spinUntil([&] { return done.load(); }, 10000));
    th.join();
    EXPECT_TRUE(callOk);
    EXPECT_EQ(deferredToken, "event-fd");
    EXPECT_EQ(blockingEvent, "event-fd");
    EXPECT_EQ(blockingReply, "reply-fd");
    EXPECT_EQ(fdsBefore, fdsAfter) << "descriptor leak in the blocking paths";
}

TEST(Paths, DefaultsFollowRuntimeDir) {
    qputenv("REMOTEWM_RUNTIME_DIR", "");
    qunsetenv("REMOTEWM_RUNTIME_DIR");
    qunsetenv("REMOTEWM_CORE_SOCKET");
    qputenv("XDG_RUNTIME_DIR", "/run/user/4242");
    EXPECT_EQ(runtimeDir(), "/run/user/4242/remotewm");
    EXPECT_EQ(coreSocketPath(), "/run/user/4242/remotewm/core.sock");
    const auto sid = SessionId::generate();
    const QString w = workerSocketPath(sid);
    EXPECT_TRUE(w.startsWith("/run/user/4242/remotewm/w-"));
    EXPECT_TRUE(w.contains(QString::fromStdString(sid.toString())));
    EXPECT_LT(w.toUtf8().size(), 100);
    qunsetenv("XDG_RUNTIME_DIR");
    EXPECT_EQ(runtimeDir(), QString("/tmp/remotewm-%1").arg(::getuid()));
    qputenv("REMOTEWM_CORE_SOCKET", "/tmp/x.sock");
    EXPECT_EQ(coreSocketPath(), "/tmp/x.sock");
    qunsetenv("REMOTEWM_CORE_SOCKET");
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
