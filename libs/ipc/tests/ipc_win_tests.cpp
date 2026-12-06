// Windows IPC (ADR 0016 §2/§3): named pipes through ipc::Server / ipc::Client, peer identity by process token, and
// handle transfer where only the broker end (every connection ipc::Server accepts, i.e. remotewm-core) duplicates.
#include <gtest/gtest.h>
#include <windows.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QLocalSocket>
#include <QUuid>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "core_api.pb.h"
#include "remotewm/ipc/client.h"
#include "remotewm/ipc/connection.h"
#include "remotewm/ipc/framing.h"
#include "remotewm/ipc/paths.h"
#include "remotewm/ipc/server.h"

using namespace remotewm;
using namespace remotewm::ipc;

namespace {

bool spinUntil(const std::function<bool()>& pred, int timeoutMs = 5000) {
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

QString uniquePipe() {
    return QStringLiteral("remotewm-test-") + QUuid::createUuid().toString(QUuid::Id128);
}

v1::ClientToCore makeInvoke(std::uint64_t id, const std::string& cmd) {
    v1::ClientToCore m;
    m.set_request_id(id);
    m.mutable_invoke_command()->set_command_id(cmd);
    return m;
}

// An anonymous pipe whose read end carries `token`; returns the read end (caller owns it).
int tokenHandle(const std::string& token) {
    HANDLE r = nullptr, w = nullptr;
    EXPECT_TRUE(::CreatePipe(&r, &w, nullptr, 4096));
    DWORD n = 0;
    EXPECT_TRUE(::WriteFile(w, token.data(), static_cast<DWORD>(token.size()), &n, nullptr));
    ::CloseHandle(w);
    return HandleToLong(r);
}
std::string readToken(int fd) {
    std::string out(256, '\0');
    DWORD n = 0;
    if (!::ReadFile(LongToHandle(fd), out.data(), static_cast<DWORD>(out.size()), &n, nullptr))
        return {};
    out.resize(n);
    return out;
}

struct Linked {
    Server server;
    Client client;
    Connection* serverSide = nullptr;
    explicit Linked(const QString& name) : client(name) {
        EXPECT_TRUE(server.listen(name));
        QObject::connect(&server, &Server::newConnection, [this](Connection* c) { serverSide = c; });
        client.start();
        EXPECT_TRUE(spinUntil([this] { return client.isConnected() && serverSide; }));
    }
};

}  // namespace

TEST(WinIpc, PipeNamesArePerUser) {
    const QString core = coreSocketPath();
    EXPECT_TRUE(core.startsWith(QStringLiteral("remotewm-S-1-"))) << core.toStdString();
    EXPECT_TRUE(core.endsWith(QStringLiteral("-core")));
    EXPECT_FALSE(core.contains(QLatin1Char('\\')));
}

TEST(WinIpc, RoundTripPeerIdentityAndSecondListenerRefused) {
    const QString name = uniquePipe();
    Linked l(name);
    ASSERT_TRUE(l.serverSide);
    EXPECT_TRUE(l.serverSide->handleBroker());
    EXPECT_FALSE(l.client.connection()->handleBroker());
    auto cred = l.serverSide->peerCredentials();
    ASSERT_TRUE(cred) << cred.error().message;
    EXPECT_EQ(cred->pid, static_cast<std::int32_t>(::GetCurrentProcessId()));
    EXPECT_TRUE(l.serverSide->peerIsSameUser());
    EXPECT_TRUE(l.client.connection()->peerIsSameUser());

    std::vector<std::uint64_t> got;
    l.serverSide->onMessage<v1::ClientToCore>(l.serverSide,
                                              [&](const v1::ClientToCore& m) { got.push_back(m.request_id()); });
    for (std::uint64_t i = 1; i <= 200; ++i)
        ASSERT_TRUE(l.client.send(makeInvoke(i, "tile.focus.slot")));
    ASSERT_TRUE(spinUntil([&] { return got.size() == 200; }));
    EXPECT_EQ(got.back(), 200u);

    Server second;
    EXPECT_EQ(second.listen(name).error().code, ErrorCode::AlreadyExists);
}

TEST(WinIpc, OtherUserRefused) {
    const QString name = uniquePipe();
    Server server;
    server.setAllowedUid(0x1234);  // not our user's hash
    ASSERT_TRUE(server.listen(name));
    int rejected = 0;
    QObject::connect(&server, &Server::peerRejected, [&](quint32, qint32) { ++rejected; });
    Client client(name);
    client.start();
    EXPECT_TRUE(spinUntil([&] { return rejected == 1; }));
}

// Peer -> broker: the client sends its own handle values; the broker pulls them (DUPLICATE_CLOSE_SOURCE).
// Broker -> peer: the broker pushes duplicates into the client, which receives ready-to-use handles.
TEST(WinIpc, HandlesCrossInBothDirections) {
    Linked l(uniquePipe());
    ASSERT_TRUE(l.serverSide);
    std::vector<std::string> atServer, atClient;
    l.serverSide->onMessageWithFds<v1::ClientToCore>(l.serverSide, [&](const v1::ClientToCore&, ReceivedFds& fds) {
        for (std::size_t i = 0; i < fds.size(); ++i) {
            const int fd = fds.take(i);
            atServer.push_back(readToken(fd));
            ::CloseHandle(LongToHandle(fd));
        }
    });
    QObject::connect(&l.client, &Client::messageReceived, [&](const QByteArray&) {
        ReceivedFds fds = l.client.takeReceivedFds();
        for (std::size_t i = 0; i < fds.size(); ++i)
            atClient.push_back(readToken(fds.peek(i)));
    });

    const int a = tokenHandle("alpha"), b = tokenHandle("bravo");
    const int pair[2] = {a, b};
    ASSERT_TRUE(l.client.sendWithFds(makeInvoke(1, "x"), pair));
    ::CloseHandle(LongToHandle(a));  // the connection made its own copies
    ::CloseHandle(LongToHandle(b));
    ASSERT_TRUE(spinUntil([&] { return atServer.size() == 2; }));
    EXPECT_EQ(atServer[0], "alpha");
    EXPECT_EQ(atServer[1], "bravo");

    const int c = tokenHandle("charlie");
    v1::CoreToClient reply;
    reply.mutable_response()->set_request_id(1);
    ASSERT_TRUE(l.serverSide->sendWithFds(reply, std::span<const int>(&c, 1)));
    ::CloseHandle(LongToHandle(c));
    ASSERT_TRUE(spinUntil([&] { return atClient.size() == 1; }));
    EXPECT_EQ(atClient[0], "charlie");
}

// Sensitive frames are wiped from our own buffer; a broker never takes over a handle value it cannot pull.
TEST(WinIpc, SensitiveSendAndBogusHandleRejected) {
    Linked l(uniquePipe());
    ASSERT_TRUE(l.serverSide);
    int received = 0;
    l.serverSide->onMessage<v1::ClientToCore>(l.serverSide, [&](const v1::ClientToCore&) { ++received; });
    const auto before = Connection::sensitiveBytesWiped();
    ASSERT_TRUE(l.client.sendSensitive(makeInvoke(9, "secret")));
    ASSERT_TRUE(spinUntil([&] { return received == 1; }));
    EXPECT_GT(Connection::sensitiveBytesWiped(), before);

    // A raw peer sends a frame declaring one handle whose value is no handle in its process: the broker rejects it.
    QString reason;
    const auto payload = makeInvoke(10, "x").SerializeAsString();
    QByteArray frame(4 + 4 + static_cast<qsizetype>(payload.size()), '\0');
    const std::uint32_t header = makeFrameHeader(static_cast<std::uint32_t>(4 + payload.size()), 1);
    std::memcpy(frame.data(), &header, 4);
    const std::uint32_t bogus = 0x7ffffff0u;
    std::memcpy(frame.data() + 4, &bogus, 4);
    std::memcpy(frame.data() + 8, payload.data(), payload.size());
    QLocalSocket raw;
    Connection* rawServerSide = nullptr;
    QObject::connect(&l.server, &Server::newConnection, [&](Connection* c) {
        rawServerSide = c;
        QObject::connect(c, &Connection::protocolError, [&](const QString& r) { reason = r; });
    });
    raw.connectToServer(l.client.path());
    ASSERT_TRUE(raw.waitForConnected(3000));
    ASSERT_TRUE(spinUntil([&] { return rawServerSide != nullptr; }));
    raw.write(frame);
    raw.flush();
    EXPECT_TRUE(spinUntil([&] { return reason.contains(QStringLiteral("handle")); })) << reason.toStdString();
}

TEST(WinIpc, BlockingReceiveKeepsHandles) {
    Linked l(uniquePipe());
    ASSERT_TRUE(l.serverSide);
    const int c = tokenHandle("delta");
    v1::CoreToClient reply;
    reply.mutable_response()->set_request_id(3);
    ASSERT_TRUE(l.serverSide->sendWithFds(reply, std::span<const int>(&c, 1)));
    ::CloseHandle(LongToHandle(c));
    auto m = l.client.connection()->waitForMessageWithFds(3000);
    ASSERT_TRUE(m) << m.error().message;
    ASSERT_EQ(m->fds.size(), 1u);
    EXPECT_EQ(readToken(m->fds.peek(0)), "delta");
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
