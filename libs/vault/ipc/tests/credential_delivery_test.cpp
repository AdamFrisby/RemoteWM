// Credential delivery over remotewm::ipc: security review 2026-12-05 finding 3 (AUTH-006/007).
#include "remotewm/vault/credential_delivery.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QLocalSocket>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

#include "remotewm/ipc/connection.h"
#include "remotewm/ipc/fd_passing.h"

using namespace remotewm;
using namespace remotewm::vault;

namespace {

const std::string kSecret = "correct horse battery staple \x01\x02 \xff";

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
void settle() {
    for (int i = 0; i < 5; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
}
int openFdCount() {
    int n = 0;
    for (int fd = 0; fd < 4096; ++fd)
        if (::fcntl(fd, F_GETFD) != -1)
            ++n;
    return n;
}

SecureBuffer sb(const std::string& s) {
    auto b = SecureBuffer::copyFromText(s);
    EXPECT_TRUE(b);
    return std::move(*b);
}
bool eq(const SecureBuffer& b, const std::string& s) {
    return b.size() == s.size() && std::memcmp(b.data(), s.data(), s.size()) == 0;
}

std::unique_ptr<ipc::Connection> adopt(int fd) {
    auto* s = new QLocalSocket;
    EXPECT_TRUE(s->setSocketDescriptor(fd));
    return std::make_unique<ipc::Connection>(s);
}

struct Pair {
    std::unique_ptr<ipc::Connection> core, worker;
    Pair() {
        auto p = ipc::makeSocketPair();
        EXPECT_TRUE(p);
        core = adopt(p->first);
        worker = adopt(p->second);
    }
};

v1::CoreToWorker provide(std::uint64_t id) {
    v1::CoreToWorker m;
    auto* pc = m.mutable_provide_credential();
    pc->set_request_id(id);
    pc->set_kind(v1::CREDENTIAL_KIND_PASSWORD);
    pc->set_username("alice");
    pc->set_domain("CORP");
    return m;
}

// Reads everything currently readable from a raw socket, collecting bytes and descriptors.
struct RawCapture {
    std::string bytes;
    std::vector<int> fds;
    void drain(int sock) {
        for (;;) {
            char buf[4096];
            iovec iov{buf, sizeof(buf)};
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 8)];
            msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof(control);
            const ssize_t n = ::recvmsg(sock, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
            if (n <= 0)
                return;
            bytes.append(buf, static_cast<std::size_t>(n));
            for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
                const std::size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                for (std::size_t i = 0; i < count; ++i) {
                    int fd;
                    std::memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                    fds.push_back(fd);
                }
            }
        }
    }
};

}  // namespace

TEST(CredentialDelivery, OneShotRoundTripOverConnections) {
    settle();
    const int before = openFdCount();
    {
        Pair p;
        int handled = 0;
        Result<SecureBuffer> got = fail(ErrorCode::Unknown);
        v1::ProvideCredential seen;
        std::size_t fdCount = 99;
        p.worker->onMessageWithFds<v1::CoreToWorker>(
            p.worker.get(), [&](const v1::CoreToWorker& m, ipc::ReceivedFds& fds) {
                ++handled;
                fdCount = fds.size();
                v1::ProvideCredential pc = m.provide_credential();
                seen = pc;
                got = receiveCredential(pc, fds);  // production policy: inline forbidden
                EXPECT_TRUE(fds.empty());          // consumed
            });
        auto m = provide(7);
        ASSERT_TRUE(sendCredentialOneShot(*p.core, m, sb(kSecret)));
        EXPECT_TRUE(m.provide_credential().credential_fd_passed());
        ASSERT_TRUE(spinUntil([&] { return handled == 1; }));
        EXPECT_EQ(fdCount, 1u);
        EXPECT_EQ(seen.secret_case(), v1::ProvideCredential::kCredentialFdPassed);
        EXPECT_EQ(seen.request_id(), 7u);
        EXPECT_EQ(seen.username(), "alice");
        EXPECT_EQ(seen.domain(), "CORP");
        ASSERT_TRUE(got) << got.error().message;
        EXPECT_TRUE(eq(*got, kSecret));

        // Several in a row, interleaved with ordinary traffic: each message gets its own channel.
        handled = 0;
        std::vector<std::string> secrets;
        p.worker->disconnect();
        p.worker->onMessageWithFds<v1::CoreToWorker>(
            p.worker.get(), [&](const v1::CoreToWorker& msg, ipc::ReceivedFds& fds) {
                ++handled;
                if (!msg.has_provide_credential()) {
                    EXPECT_TRUE(fds.empty());
                    return;
                }
                v1::ProvideCredential pc = msg.provide_credential();
                auto s = receiveCredential(pc, fds);
                ASSERT_TRUE(s);
                secrets.emplace_back(reinterpret_cast<const char*>(s->data()), s->size());
            });
        for (std::uint64_t i = 0; i < 20; ++i) {
            auto pm = provide(100 + i);
            ASSERT_TRUE(sendCredentialOneShot(*p.core, pm, sb("pw-" + std::to_string(i))));
            v1::CoreToWorker other;
            other.mutable_shutdown();
            ASSERT_TRUE(p.core->send(other));
        }
        ASSERT_TRUE(spinUntil([&] { return handled == 40; }));
        ASSERT_EQ(secrets.size(), 20u);
        for (std::size_t i = 0; i < 20; ++i)
            EXPECT_EQ(secrets[i], "pw-" + std::to_string(i));
    }
    settle();
    EXPECT_EQ(openFdCount(), before) << "descriptor leak";
}

TEST(CredentialDelivery, SecretNeverOnTheControlChannelAndReadableOnce) {
    settle();
    const int before = openFdCount();
    {
        auto p = ipc::makeSocketPair();
        ASSERT_TRUE(p);
        auto core = adopt(p->first);
        const int raw = p->second;

        auto m = provide(1);
        m.mutable_provide_credential()->set_inline_secret(kSecret);  // a careless caller: must be replaced
        ASSERT_TRUE(sendCredentialOneShot(*core, m, sb(kSecret)));
        EXPECT_EQ(m.provide_credential().secret_case(), v1::ProvideCredential::kCredentialFdPassed);
        ASSERT_TRUE(core->flush(1000));

        RawCapture cap;
        cap.drain(raw);
        ASSERT_GE(cap.bytes.size(), ipc::kFrameHeaderBytes);
        EXPECT_EQ(cap.bytes.find(kSecret), std::string::npos) << "secret travelled on the control channel";
        EXPECT_EQ(cap.bytes.find(kSecret.substr(0, 12)), std::string::npos);
        EXPECT_EQ(static_cast<unsigned char>(cap.bytes[3]) >> 5, 1u) << "frame must declare exactly one descriptor";
        v1::CoreToWorker parsed;
        ASSERT_TRUE(parsed.ParseFromArray(cap.bytes.data() + 4, static_cast<int>(cap.bytes.size() - 4)));
        EXPECT_TRUE(parsed.provide_credential().credential_fd_passed());
        EXPECT_TRUE(parsed.provide_credential().inline_secret().empty());
        ASSERT_EQ(cap.fds.size(), 1u);

        const int spy = ::dup(cap.fds[0]);  // a second holder of the same channel
        auto first = receiveCredentialOneShot(cap.fds[0]);
        ASSERT_TRUE(first) << first.error().message;
        EXPECT_TRUE(eq(*first, kSecret));
        EXPECT_EQ(::fcntl(cap.fds[0], F_GETFD), -1) << "descriptor must be consumed";
        auto second = receiveCredentialOneShot(spy);
        ASSERT_FALSE(second);
        EXPECT_EQ(second.error().code, ErrorCode::Unavailable);  // it existed on the wire exactly once
        ::close(raw);
    }
    settle();
    EXPECT_EQ(openFdCount(), before) << "descriptor leak";
}

TEST(CredentialDelivery, CrossProcessWorker) {
    auto p = ipc::makeSocketPair();
    ASSERT_TRUE(p);
    int report[2];
    ASSERT_EQ(::pipe(report), 0);
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {  // worker process: raw socket only (no Qt after fork)
        ::close(p->first);
        ::close(report[0]);
        char ok = 'N';
        pollfd pf{p->second, POLLIN, 0};
        if (::poll(&pf, 1, 5000) == 1) {
            RawCapture cap;
            cap.drain(p->second);
            if (cap.fds.size() == 1) {
                auto got = receiveCredentialOneShot(cap.fds[0]);
                if (got && eq(*got, kSecret) && cap.bytes.find(kSecret) == std::string::npos)
                    ok = 'Y';
            }
        }
        (void)!::write(report[1], &ok, 1);
        ::_exit(0);
    }
    ::close(report[1]);
    ::close(p->second);
    {
        auto core = adopt(p->first);
        auto m = provide(3);
        ASSERT_TRUE(sendCredentialOneShot(*core, m, sb(kSecret)));
        ASSERT_TRUE(core->flush(2000));
        char ok = 0;
        ASSERT_EQ(::read(report[0], &ok, 1), 1);
        EXPECT_EQ(ok, 'Y');
    }
    ::close(report[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
}

TEST(CredentialDelivery, InlineOnlyBehindExplicitTestFlag) {
    settle();
    const int before = openFdCount();
    {
        Pair p;
        std::vector<Result<SecureBuffer>> results;
        std::vector<bool> wiped;
        InlineSecretPolicy policy = InlineSecretPolicy::Forbid;
        p.worker->onMessageWithFds<v1::CoreToWorker>(
            p.worker.get(), [&](const v1::CoreToWorker& m, ipc::ReceivedFds& fds) {
                v1::ProvideCredential pc = m.provide_credential();
                results.push_back(receiveCredential(pc, fds, policy));
                wiped.push_back(pc.secret_case() != v1::ProvideCredential::kInlineSecret && pc.inline_secret().empty());
            });
        const std::uint64_t wipedBefore = ipc::Connection::sensitiveBytesWiped();
        auto m = provide(1);
        ASSERT_TRUE(sendCredentialInlineForTests(*p.core, m, sb(kSecret)));
        EXPECT_EQ(m.provide_credential().secret_case(), v1::ProvideCredential::SECRET_NOT_SET)
            << "sender copy not cleared";
        EXPECT_GT(ipc::Connection::sensitiveBytesWiped() - wipedBefore, kSecret.size()) << "frame buffer not zeroised";
        ASSERT_TRUE(spinUntil([&] { return results.size() == 1; }));
        ASSERT_FALSE(results[0]);  // default policy: production workers refuse inline secrets
        EXPECT_EQ(results[0].error().code, ErrorCode::PermissionDenied);
        EXPECT_TRUE(wiped[0]);

        policy = InlineSecretPolicy::AllowForTestsOnly;
        m = provide(2);
        ASSERT_TRUE(sendCredentialInlineForTests(*p.core, m, sb(kSecret)));
        ASSERT_TRUE(spinUntil([&] { return results.size() == 2; }));
        ASSERT_TRUE(results[1]);
        EXPECT_TRUE(eq(*results[1], kSecret));
        EXPECT_TRUE(wiped[1]);

        // Cancelled / empty.
        m = provide(3);
        m.mutable_provide_credential()->set_cancelled(true);
        ASSERT_TRUE(p.core->send(m));
        ASSERT_TRUE(p.core->send(provide(4)));
        ASSERT_TRUE(spinUntil([&] { return results.size() == 4; }));
        EXPECT_EQ(results[2].error().code, ErrorCode::Cancelled);
        EXPECT_EQ(results[3].error().code, ErrorCode::Cancelled);
    }
    settle();
    EXPECT_EQ(openFdCount(), before) << "descriptor leak";
}

TEST(CredentialDelivery, RejectsWrongDescriptorsAndBadInputs) {
    settle();
    const int before = openFdCount();
    {
        Pair p;
        std::vector<ErrorCode> codes;
        p.worker->onMessageWithFds<v1::CoreToWorker>(
            p.worker.get(), [&](const v1::CoreToWorker& m, ipc::ReceivedFds& fds) {
                v1::ProvideCredential pc = m.provide_credential();
                auto r = receiveCredential(pc, fds, InlineSecretPolicy::Forbid, std::chrono::milliseconds(200));
                codes.push_back(r ? ErrorCode::Unknown : r.error().code);
            });
        auto claim = provide(1);
        claim.mutable_provide_credential()->set_credential_fd_passed(true);

        ASSERT_TRUE(p.core->send(claim));  // claims an fd, none attached
        int pipefd[2];
        ASSERT_EQ(::pipe2(pipefd, O_CLOEXEC), 0);
        ASSERT_TRUE(p.core->sendWithFds(claim, std::span<const int>(pipefd, 2)));  // two descriptors
        ASSERT_TRUE(p.core->sendWithFds(claim, std::span<const int>(pipefd, 1)));  // one, but a pipe
        auto ch = createOneShotChannel();
        ASSERT_TRUE(ch);
        const int w = ch->workerEnd.get();
        ASSERT_TRUE(p.core->sendWithFds(claim, std::span<const int>(&w, 1)));  // right kind, sender dies silent
        ch->workerEnd.reset();
        ch->brokerEnd.reset();
        auto ch2 = createOneShotChannel();
        ASSERT_TRUE(ch2);
        const int w2 = ch2->workerEnd.get();
        ASSERT_TRUE(p.core->sendWithFds(claim, std::span<const int>(&w2, 1)));  // sender stalls: timeout
        ch2->workerEnd.reset();
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        ASSERT_TRUE(spinUntil([&] { return codes.size() == 5; }));
        EXPECT_EQ(codes[0], ErrorCode::ProtocolError);
        EXPECT_EQ(codes[1], ErrorCode::ProtocolError);
        EXPECT_EQ(codes[2], ErrorCode::ProtocolError);
        EXPECT_EQ(codes[3], ErrorCode::Unavailable);
        EXPECT_EQ(codes[4], ErrorCode::Timeout);

        EXPECT_EQ(receiveCredentialOneShot(-1).error().code, ErrorCode::InvalidArgument);

        // Sender-side refusals: nothing is sent, the secret is still consumed.
        const std::size_t handledBefore = codes.size();
        auto big = SecureBuffer::random(kMaxCredentialOneShotBytes + 1);
        ASSERT_TRUE(big);
        auto m = provide(9);
        EXPECT_EQ(sendCredentialOneShot(*p.core, m, std::move(*big)).error().code, ErrorCode::ResourceExhausted);
        v1::CoreToWorker notCredential;
        notCredential.mutable_shutdown();
        EXPECT_EQ(sendCredentialOneShot(*p.core, notCredential, sb(kSecret)).error().code, ErrorCode::InvalidArgument);
        EXPECT_EQ(sendCredentialInlineForTests(*p.core, notCredential, sb(kSecret)).error().code,
                  ErrorCode::InvalidArgument);
        settle();
        EXPECT_EQ(codes.size(), handledBefore);

        // Largest allowed secret goes through without blocking the sender.
        auto maxSecret = SecureBuffer::random(kMaxCredentialOneShotBytes);
        ASSERT_TRUE(maxSecret);
        auto copy = maxSecret->clone();
        ASSERT_TRUE(copy);
        Result<SecureBuffer> got = fail(ErrorCode::Unknown);
        p.worker->disconnect();
        bool done = false;
        p.worker->onMessageWithFds<v1::CoreToWorker>(p.worker.get(),
                                                     [&](const v1::CoreToWorker& msg, ipc::ReceivedFds& fds) {
                                                         v1::ProvideCredential pc = msg.provide_credential();
                                                         got = receiveCredential(pc, fds);
                                                         done = true;
                                                     });
        m = provide(10);
        ASSERT_TRUE(sendCredentialOneShot(*p.core, m, std::move(*copy)));
        ASSERT_TRUE(spinUntil([&] { return done; }));
        ASSERT_TRUE(got);
        EXPECT_TRUE(got->constantTimeEquals(*maxSecret));

        p.worker.reset();
        ASSERT_TRUE(spinUntil([&] { return !p.core->isOpen(); }));
        m = provide(11);
        EXPECT_EQ(sendCredentialOneShot(*p.core, m, sb(kSecret)).error().code, ErrorCode::Unavailable);
    }
    settle();
    EXPECT_EQ(openFdCount(), before) << "descriptor leak";
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
