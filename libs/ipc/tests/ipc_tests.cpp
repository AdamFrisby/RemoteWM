#include <atomic>
#include <cstring>
#include <functional>
#include <thread>
#include <memory>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include "core_api.pb.h"
#include "worker_control.pb.h"
#include "rws/ipc/auth.h"
#include "rws/ipc/client.h"
#include "rws/ipc/connection.h"
#include "rws/ipc/fd_passing.h"
#include "rws/ipc/framing.h"
#include "rws/ipc/paths.h"
#include "rws/ipc/server.h"

using namespace rws;
using namespace rws::ipc;

namespace {

bool spinUntil(const std::function<bool()>& pred, int timeoutMs = 3000) {
    QElapsedTimer t;
    t.start();
    while (!pred()) {
        if (t.elapsed() > timeoutMs) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    return true;
}

struct Fixture : ::testing::Test {
    QTemporaryDir tmp;
    QString sock() const { return tmp.path() + "/rws/core.sock"; }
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
    for (qsizetype i = 0; i < all.size(); ++i) ASSERT_TRUE(d.feed(all.constData() + i, 1));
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
    struct stat st {};
    ASSERT_EQ(::stat(QFile::encodeName(sock()).constData(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    ASSERT_EQ(::stat(QFile::encodeName(tmp.path() + "/rws").constData(), &st), 0);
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

    for (std::uint64_t i = 1; i <= 50; ++i) ASSERT_TRUE(client.send(makeInvoke(i, "tile.focus.slot")));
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
        result = client.call<v1::CoreToClient>(req, 3000, [](const v1::CoreToClient& m) {
            return m.has_response() && m.response().request_id() == 42;
        });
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
    ASSERT_TRUE(ensurePrivateDir(tmp.path() + "/rws"));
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

TEST(Paths, DefaultsFollowRuntimeDir) {
    qputenv("RWS_RUNTIME_DIR", "");
    qunsetenv("RWS_RUNTIME_DIR");
    qunsetenv("RWS_CORE_SOCKET");
    qputenv("XDG_RUNTIME_DIR", "/run/user/4242");
    EXPECT_EQ(runtimeDir(), "/run/user/4242/rws");
    EXPECT_EQ(coreSocketPath(), "/run/user/4242/rws/core.sock");
    const auto sid = SessionId::generate();
    const QString w = workerSocketPath(sid);
    EXPECT_TRUE(w.startsWith("/run/user/4242/rws/w-"));
    EXPECT_TRUE(w.contains(QString::fromStdString(sid.toString())));
    EXPECT_LT(w.toUtf8().size(), 100);
    qunsetenv("XDG_RUNTIME_DIR");
    EXPECT_EQ(runtimeDir(), QString("/tmp/rws-%1").arg(::getuid()));
    qputenv("RWS_CORE_SOCKET", "/tmp/x.sock");
    EXPECT_EQ(coreSocketPath(), "/tmp/x.sock");
    qunsetenv("RWS_CORE_SOCKET");
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
