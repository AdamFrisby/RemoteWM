// Credential delivery on Windows (ADR 0016): core (the broker end of an ipc::Server connection) creates the anonymous
// one-shot pipe, pushes its read end into the worker with ProvideCredential, writes the secret once; the worker
// receives a ready handle and reads exactly one secret.
#include <gtest/gtest.h>
#include <windows.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QUuid>
#include <cstring>
#include <functional>
#include <string>

#include "remotewm/ipc/client.h"
#include "remotewm/ipc/connection.h"
#include "remotewm/ipc/server.h"
#include "remotewm/vault/credential_delivery.h"

using namespace remotewm;
using namespace remotewm::vault;

namespace {
const std::string kSecret = "correct horse battery staple \x01\x02 \xff";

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
SecureBuffer sb(const std::string& s) {
    auto b = SecureBuffer::copyFromText(s);
    EXPECT_TRUE(b);
    return std::move(*b);
}
v1::CoreToWorker provide(std::uint64_t id) {
    v1::CoreToWorker m;
    auto* pc = m.mutable_provide_credential();
    pc->set_request_id(id);
    pc->set_kind(v1::CREDENTIAL_KIND_PASSWORD);
    pc->set_username("alice");
    return m;
}
}  // namespace

TEST(CredentialDeliveryWin, OneShotThroughTheBroker) {
    const QString name = QStringLiteral("remotewm-test-") + QUuid::createUuid().toString(QUuid::Id128);
    ipc::Server server;  // "core"
    ASSERT_TRUE(server.listen(name));
    ipc::Connection* core = nullptr;
    QObject::connect(&server, &ipc::Server::newConnection, [&](ipc::Connection* c) { core = c; });
    ipc::Client worker(name);
    worker.start();
    ASSERT_TRUE(spinUntil([&] { return worker.isConnected() && core; }));

    Result<SecureBuffer> got = fail(ErrorCode::Unknown);
    int handled = 0;
    worker.connection()->onMessageWithFds<v1::CoreToWorker>(worker.connection(),
                                                            [&](const v1::CoreToWorker& m, ipc::ReceivedFds& fds) {
                                                                ++handled;
                                                                v1::ProvideCredential pc = m.provide_credential();
                                                                EXPECT_TRUE(pc.credential_fd_passed());
                                                                got = receiveCredential(pc, fds);
                                                            });
    auto m = provide(7);
    ASSERT_TRUE(sendCredentialOneShot(*core, m, sb(kSecret)));
    EXPECT_FALSE(m.provide_credential().has_inline_secret());
    ASSERT_TRUE(spinUntil([&] { return handled == 1; }));
    ASSERT_TRUE(got) << got.error().message;
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(got->data()), got->size()), kSecret);
}

TEST(CredentialDeliveryWin, InlineRefusedByDefault) {
    v1::ProvideCredential pc;
    pc.set_inline_secret("nope");
    ipc::ReceivedFds none;
    EXPECT_FALSE(receiveCredential(pc, none));
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
