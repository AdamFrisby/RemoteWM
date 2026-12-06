// Integration tests: real relay on loopback, real TLS, real UDP emission to a loopback port.
#include <arpa/inet.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "relay.h"
#include "remotewm/companion_client/client.h"
#include "remotewm/wol/packet.h"

using namespace remotewm;
using namespace remotewm::companion;
namespace cc = remotewm::companion_client;
using testing::HasSubstr;

namespace {

struct UdpListener {
    int fd = -1;
    std::uint16_t port = 0;
    UdpListener() {
        fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
        socklen_t len = sizeof a;
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
    }
    ~UdpListener() { ::close(fd); }
    std::vector<std::uint8_t> recv(int timeoutMs) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, timeoutMs) <= 0)
            return {};
        std::vector<std::uint8_t> buf(512);
        auto n = ::recv(fd, buf.data(), buf.size(), 0);
        buf.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        return buf;
    }
    int drain(int timeoutMs = 150) {
        int n = 0;
        while (!recv(timeoutMs).empty())
            ++n;
        return n;
    }
};

std::int64_t realNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

class RelayTest : public testing::Test {
protected:
    void SetUp() override {
        char tmpl[] = "/tmp/remotewm-companion-test-XXXXXX";
        ASSERT_NE(::mkdtemp(tmpl), nullptr);
        dir_ = tmpl;
        store_ = std::make_unique<StateStore>(dir_ / "state");
        ASSERT_TRUE(store_->init("test-relay"));
        clock_ = realNowMs();

        RelayConfig cfg;
        cfg.name = "test-relay";
        cfg.listenAddress = "127.0.0.1";
        cfg.port = 0;
        cfg.allowed = {{approved_, "approved-box"}};
        cfg.interfaceBroadcasts = false;
        cfg.explicitTargets = {wol::UdpTarget{"127.0.0.1", udp_.port, {}}};
        cfg.burst = {2, std::chrono::milliseconds(5)};
        cfg.maxWakesPerMinute = 3;
        cfg.ioTimeout = std::chrono::milliseconds(2000);
        server_ = std::make_unique<RelayServer>(cfg, *store_, [this] { return clock_.load(); });
        auto port = server_->start();
        ASSERT_TRUE(port) << port.error().message;
        address_ = cc::CompanionAddress{"127.0.0.1", *port, std::chrono::milliseconds(3000)};
    }
    void TearDown() override {
        server_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    cc::Client enrolled(const std::vector<int>& scopes = {1, 2}, const char* name = "desk-controller") {
        auto id = cc::generateIdentity(name);
        EXPECT_TRUE(id);
        cc::Client client(address_, *id);
        auto code = store_->createEnrolmentCode(scopes, std::chrono::seconds(60), clock_);
        EXPECT_TRUE(code);
        lastCode_ = code.value_or("");
        auto r = client.enrol(lastCode_, name);
        EXPECT_TRUE(r) << (r ? "" : r.error().message);
        return client;
    }
    std::string auditLog() const {
        std::ifstream in(dir_ / "state" / "audit.log");
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    const wol::MacAddress approved_ = *wol::MacAddress::parse("02:aa:bb:cc:dd:01");
    const wol::MacAddress unapproved_ = *wol::MacAddress::parse("02:aa:bb:cc:dd:02");
    std::filesystem::path dir_;
    UdpListener udp_;
    std::unique_ptr<StateStore> store_;
    std::unique_ptr<RelayServer> server_;
    std::atomic<std::int64_t> clock_{0};
    cc::CompanionAddress address_;
    std::string lastCode_;
};

}  // namespace

TEST_F(RelayTest, EnrolmentPinsMutualIdentity) {
    auto id = cc::generateIdentity("desk-controller");
    ASSERT_TRUE(id);
    cc::Client client(address_, *id);
    auto code = store_->createEnrolmentCode({1, 2}, std::chrono::seconds(60), clock_);
    ASSERT_TRUE(code);
    auto r = client.enrol(*code, "desk-controller");
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->companionFingerprint, store_->fingerprint());
    EXPECT_EQ(client.pinnedCompanionFingerprint(), store_->fingerprint());
    EXPECT_EQ(r->companionId, store_->companionId());
    EXPECT_EQ(r->companionName, "test-relay");
    EXPECT_THAT(r->grantedScopes, testing::ElementsAre(cc::Scope::HealthRead, cc::Scope::RelayWake));
    auto controllers = store_->controllers();
    ASSERT_TRUE(controllers);
    ASSERT_EQ(controllers->size(), 1u);
    EXPECT_EQ((*controllers)[0].fingerprint, *cc::certificateFingerprint(id->certificatePem));
    EXPECT_EQ((*controllers)[0].name, "desk-controller");

    // One-time: the same code cannot enrol a second controller.
    auto id2 = cc::generateIdentity("other");
    cc::Client second(address_, *id2);
    auto again = second.enrol(*code, "other");
    ASSERT_FALSE(again);
    EXPECT_EQ(again.error().code, ErrorCode::Unauthenticated);
    EXPECT_TRUE(second.pinnedCompanionFingerprint().empty());
    // Neither the code nor its derived key is in the audit log.
    EXPECT_THAT(auditLog(), testing::Not(HasSubstr(code->substr(0, 9))));
}

TEST_F(RelayTest, EnrolledControllerWakeEmitsMagicPacket) {
    auto client = enrolled();
    cc::WakeOptions withId;
    withId.endpointId = "3f2b6c1e-0000-4000-8000-000000000001";
    auto r = client.wake(approved_, withId);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->packetsSent, 2u);  // 2 bursts x 1 target: emission, not wake proof
    EXPECT_EQ(r->targets, 1u);
    EXPECT_EQ(udp_.recv(2000), wol::buildMagicPacket(approved_));
    EXPECT_EQ(udp_.recv(2000), wol::buildMagicPacket(approved_));

    auto h = client.health();
    ASSERT_TRUE(h) << h.error().message;
    EXPECT_EQ(h->companionId, store_->companionId());
    EXPECT_EQ(h->unixTimeMs, clock_.load());
    EXPECT_THAT(h->implementedScopes,
                testing::ElementsAre(cc::Scope::HealthRead, cc::Scope::RelayWake, cc::Scope::VirtualDesktopEnumerate,
                                     cc::Scope::VirtualDesktopProject, cc::Scope::VirtualOutputManage,
                                     cc::Scope::SeamlessWindows));

    const auto log = auditLog();
    EXPECT_THAT(log, HasSubstr("\"op\":\"wake\""));
    EXPECT_THAT(log, HasSubstr("\"mac\":\"02:aa:bb:cc:dd:01\""));
    EXPECT_THAT(log, HasSubstr("\"result\":\"STATUS_OK\""));
    EXPECT_THAT(log, HasSubstr("\"controller_name\":\"desk-controller\""));
    EXPECT_THAT(log, HasSubstr("\"packets_sent\":2"));
    EXPECT_THAT(log, HasSubstr("3f2b6c1e-0000-4000-8000-000000000001"));
}

TEST_F(RelayTest, UnenrolledClientRejected) {
    auto id = cc::generateIdentity("stranger");
    ASSERT_TRUE(id);
    // The stranger even knows the companion's real fingerprint.
    cc::Client stranger(address_, *id, store_->fingerprint());
    auto w = stranger.wake(approved_);
    ASSERT_FALSE(w);
    EXPECT_EQ(w.error().code, ErrorCode::Unauthenticated);
    EXPECT_EQ(stranger.health().error().code, ErrorCode::Unauthenticated);
    // Wrong enrolment code.
    cc::Client guesser(address_, *id);
    (void)store_->createEnrolmentCode({1, 2}, std::chrono::seconds(60), clock_);
    auto e = guesser.enrol("0000-0000-0000-0000-0000-0000-0000-0000", "stranger");
    ASSERT_FALSE(e);
    EXPECT_EQ(e.error().code, ErrorCode::Unauthenticated);
    EXPECT_EQ(udp_.drain(), 0);
    EXPECT_THAT(auditLog(), HasSubstr("STATUS_UNAUTHENTICATED"));
}

TEST_F(RelayTest, EnrolmentCodeLockedOutAfterRepeatedFailures) {
    auto code = store_->createEnrolmentCode({1, 2}, std::chrono::seconds(60), clock_);
    ASSERT_TRUE(code);
    auto id = cc::generateIdentity("guesser");
    cc::Client guesser(address_, *id);
    for (int i = 0; i < 5; ++i)
        EXPECT_FALSE(guesser.enrol("1111-1111-1111-1111-1111-1111-1111-1111", "guesser"));
    EXPECT_EQ(guesser.enrol(*code, "guesser").error().code, ErrorCode::Unauthenticated);  // real code is now dead
}

TEST_F(RelayTest, ExpiredEnrolmentCodeRejected) {
    auto code = store_->createEnrolmentCode({1, 2}, std::chrono::seconds(30), clock_);
    ASSERT_TRUE(code);
    clock_ += 31'000;
    auto id = cc::generateIdentity("late");
    cc::Client late(address_, *id);
    EXPECT_EQ(late.enrol(*code, "late").error().code, ErrorCode::Unauthenticated);
}

TEST_F(RelayTest, UnapprovedMacRejected) {
    auto client = enrolled();
    auto r = client.wake(unapproved_);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::PermissionDenied);
    EXPECT_THAT(r.error().message, HasSubstr("STATUS_MAC_NOT_ALLOWED"));
    EXPECT_EQ(udp_.drain(), 0);
    EXPECT_THAT(auditLog(), HasSubstr("\"mac\":\"02:aa:bb:cc:dd:02\""));
    EXPECT_THAT(auditLog(), HasSubstr("STATUS_MAC_NOT_ALLOWED"));
}

TEST_F(RelayTest, ReplayedRequestRejected) {
    auto client = enrolled();
    cc::WakeOptions opts;
    opts.nonce = std::array<std::uint8_t, 16>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    opts.issuedAtUnixMs = clock_.load();
    ASSERT_TRUE(client.wake(approved_, opts));
    EXPECT_EQ(udp_.drain(), 2);
    auto replay = client.wake(approved_, opts);  // byte-identical request
    ASSERT_FALSE(replay);
    EXPECT_EQ(replay.error().code, ErrorCode::PermissionDenied);
    EXPECT_THAT(replay.error().message, HasSubstr("STATUS_REPLAYED"));
    EXPECT_EQ(udp_.drain(), 0);
    // Still rejected just before it would expire; a fresh nonce is fine.
    clock_ += 10'000;
    EXPECT_THAT(client.wake(approved_, opts).error().message, HasSubstr("STATUS_REPLAYED"));
    opts.nonce.reset();
    opts.issuedAtUnixMs = clock_.load();
    EXPECT_TRUE(client.wake(approved_, opts));
}

TEST_F(RelayTest, StaleOrFutureTimestampRejected) {
    auto client = enrolled();
    for (std::int64_t skew : {-300'000, 300'000}) {
        cc::WakeOptions opts;
        opts.issuedAtUnixMs = clock_.load() + skew;
        auto r = client.wake(approved_, opts);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::InvalidArgument);
        EXPECT_THAT(r.error().message, HasSubstr("STATUS_EXPIRED"));
    }
    // Captured request replayed after its expiry (nonce cache may have forgotten it): still rejected.
    cc::WakeOptions opts;
    opts.nonce = std::array<std::uint8_t, 16>{9};
    opts.issuedAtUnixMs = clock_.load();
    ASSERT_TRUE(client.wake(approved_, opts));
    clock_ += 120'000;
    EXPECT_THAT(client.wake(approved_, opts).error().message, HasSubstr("STATUS_EXPIRED"));
    EXPECT_EQ(udp_.drain(), 2);
}

TEST_F(RelayTest, RateLimitEnforced) {
    auto client = enrolled();
    auto wakeNow = [&] {
        cc::WakeOptions opts;
        opts.issuedAtUnixMs = clock_.load();
        return client.wake(approved_, opts);
    };
    for (int i = 0; i < 3; ++i)
        EXPECT_TRUE(wakeNow()) << i;
    auto limited = wakeNow();
    ASSERT_FALSE(limited);
    EXPECT_EQ(limited.error().code, ErrorCode::ResourceExhausted);
    EXPECT_THAT(limited.error().message, HasSubstr("STATUS_RATE_LIMITED"));
    EXPECT_EQ(udp_.drain(), 6);  // 3 accepted x 2 bursts; nothing for the limited one
    clock_ += 61'000;
    EXPECT_TRUE(wakeNow());
    EXPECT_EQ(udp_.drain(), 2);
    EXPECT_THAT(auditLog(), HasSubstr("STATUS_RATE_LIMITED"));
}

TEST_F(RelayTest, ScopesAreEnforcedAndUnimplementedOnesAreUnsupported) {
    auto healthOnly = enrolled({1}, "health-only");
    EXPECT_TRUE(healthOnly.health());
    auto w = healthOnly.wake(approved_);
    ASSERT_FALSE(w);
    EXPECT_EQ(w.error().code, ErrorCode::PermissionDenied);
    EXPECT_THAT(w.error().message, HasSubstr("relay.wake"));
    EXPECT_EQ(udp_.drain(), 0);

    auto full = enrolled();
    // No scope has a generic operation (the implemented ones have dedicated messages): never fake success.
    for (auto s :
         {cc::Scope::NotificationRead, cc::Scope::AudioCapture, cc::Scope::FileTransfer, cc::Scope::PowerActions,
          cc::Scope::ProcessJob, cc::Scope::SessionState, cc::Scope::VirtualDesktopEnumerate,
          cc::Scope::VirtualDesktopProject, cc::Scope::VirtualOutputManage, cc::Scope::SeamlessWindows}) {
        auto r = full.requestScope(s);
        ASSERT_FALSE(r) << cc::toString(s);
        EXPECT_EQ(r.error().code, ErrorCode::Unsupported) << cc::toString(s);
    }
    // Unimplemented scopes cannot even be granted; the implemented endpoint scopes can.
    for (int unimplemented : {3, 4, 5, 6, 7, 8})
        EXPECT_EQ(store_->createEnrolmentCode({unimplemented}, std::chrono::seconds(60), clock_).error().code,
                  ErrorCode::Unsupported);
    EXPECT_TRUE(store_->createEnrolmentCode({1, 9, 10, 11, 12, 13}, std::chrono::seconds(60), clock_));
}

TEST_F(RelayTest, ChangedCompanionIdentityFailsClosed) {
    auto client = enrolled();
    auto id = cc::generateIdentity("desk-controller");
    cc::Client wrongPin(address_, *id, std::string(64, 'a'));
    EXPECT_EQ(wrongPin.wake(approved_).error().code, ErrorCode::IdentityMismatch);
    EXPECT_EQ(wrongPin.health().error().code, ErrorCode::IdentityMismatch);
    cc::Client noPin(address_, *id);
    EXPECT_EQ(noPin.wake(approved_).error().code, ErrorCode::Unauthenticated);
    EXPECT_EQ(udp_.drain(), 0);
}

TEST_F(RelayTest, RevokedControllerRejected) {
    auto client = enrolled();
    ASSERT_TRUE(client.health());
    auto controllers = store_->controllers();
    ASSERT_TRUE(controllers);
    ASSERT_TRUE(store_->revokeController(controllers->front().fingerprint.substr(0, 16)));
    EXPECT_EQ(client.wake(approved_).error().code, ErrorCode::Unauthenticated);
    EXPECT_EQ(udp_.drain(), 0);
}

// ADR 0013: start_stream (scope `stream`). A fake sender proves which secret reached it through fd 3 (SHA-256 prefix
// in its READY line): it must equal the controller's exporter-derived secret, which never crosses the wire.
TEST_F(RelayTest, StartStreamKeysTheSenderFromTheTlsExporterAndEnforcesTheScope) {
    const auto script = dir_ / "fake-stream-host";
    {
        std::ofstream f(script);
        f << "#!/bin/sh\nh=$(head -c 32 <&3 | sha256sum | cut -c1-16)\n"
             "echo \"READY 4242 640 480 tiles-zstd fake-$h\" >&4\nexec 3<&- 4>&-\nexec sleep 30\n";
    }
    std::filesystem::permissions(script, std::filesystem::perms::owner_all);
    RelayConfig cfg;
    cfg.name = "stream-relay";
    cfg.listenAddress = "127.0.0.1";
    cfg.port = 0;
    cfg.ioTimeout = std::chrono::milliseconds(2000);
    cfg.stream.enabled = true;
    cfg.stream.display = ":99";
    cfg.stream.hostPath = script.string();
    RelayServer streamServer(cfg, *store_, [this] { return clock_.load(); });
    auto port = streamServer.start();
    ASSERT_TRUE(port) << port.error().message;
    const cc::CompanionAddress addr{"127.0.0.1", *port, std::chrono::milliseconds(3000)};
    auto enrolAt = [&](const std::vector<int>& scopes, const char* name) {
        auto id = cc::generateIdentity(name);
        cc::Client client(addr, *id);
        auto code = store_->createEnrolmentCode(scopes, std::chrono::seconds(60), clock_);
        EXPECT_TRUE(code);
        auto r = client.enrol(code.value_or(""), name);
        EXPECT_TRUE(r) << (r ? "" : r.error().message);
        return client;
    };
    cc::StartStreamRequest req;
    req.sessionId = SessionId::generate();

    auto noScope = enrolAt({1}, "viewer");
    auto denied = noScope.startStream(req);
    ASSERT_FALSE(denied);
    EXPECT_EQ(denied.error().code, ErrorCode::PermissionDenied);
    EXPECT_THAT(denied.error().message, HasSubstr("stream"));

    auto client = enrolAt({1, 13}, "streamer");
    auto health = client.health();
    ASSERT_TRUE(health);
    EXPECT_THAT(health->implementedScopes, testing::Contains(cc::Scope::Stream));
    EXPECT_THAT(health->grantedScopes, testing::Contains(cc::Scope::Stream));
    auto started = client.startStream(req);
    ASSERT_TRUE(started) << started.error().message;
    EXPECT_EQ(started->udpPort, 4242);
    EXPECT_EQ(started->width, 640u);
    EXPECT_EQ(started->height, 480u);
    EXPECT_EQ(started->codec, "tiles-zstd");
    ASSERT_EQ(started->sessionSecret.size(), 32u);
    const auto digest = tls::sha256(started->sessionSecret.view());
    EXPECT_EQ(started->capture, "fake-" + tls::toHex(digest).substr(0, 16));
    // A second session (new TLS connection, new session id) gets a different secret.
    cc::StartStreamRequest req2;
    req2.sessionId = SessionId::generate();
    auto again = client.startStream(req2);
    ASSERT_TRUE(again) << again.error().message;
    EXPECT_NE(again->sessionSecret.view(), started->sessionSecret.view());
    // Limits and validation.
    cc::StartStreamRequest third;
    third.sessionId = SessionId::generate();
    EXPECT_EQ(client.startStream(third).error().code, ErrorCode::ResourceExhausted);  // max_sessions = 2
    cc::StartStreamRequest badCodec;
    badCodec.sessionId = SessionId::generate();
    badCodec.codec = "mjpeg";
    EXPECT_EQ(client.startStream(badCodec).error().code, ErrorCode::InvalidArgument);
    EXPECT_FALSE(client.startStream(cc::StartStreamRequest{}));  // nil session id
    // The audit log records the operation, never the secret.
    const auto audit = auditLog();
    EXPECT_THAT(audit, HasSubstr("stream.start"));
    EXPECT_THAT(audit, testing::Not(HasSubstr(tls::toHex(std::span<const std::uint8_t>(
                           reinterpret_cast<const std::uint8_t*>(started->sessionSecret.view().data()), 32)))));
    streamServer.stop();  // terminates both fake senders
}

// The relay without a stream section answers Unsupported (scope granted, nothing to stream).
TEST_F(RelayTest, StartStreamWithoutStreamConfigIsUnsupported) {
    auto client = enrolled({1, 13}, "streamer");
    cc::StartStreamRequest req;
    req.sessionId = SessionId::generate();
    auto r = client.startStream(req);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::Unsupported);
    auto health = client.health();
    ASSERT_TRUE(health);
    EXPECT_THAT(health->implementedScopes, testing::Not(testing::Contains(cc::Scope::Stream)));
}

TEST(RelayConfigTest, ParsesExampleAndRejectsBadInput) {
    auto c = RelayConfig::fromJson(RelayConfig::exampleJson());
    ASSERT_TRUE(c) << c.error().message;
    ASSERT_EQ(c->allowed.size(), 1u);
    EXPECT_EQ(c->allowed[0].mac.toString(), "00:11:22:33:44:55");
    EXPECT_EQ(c->port, 47810);
    EXPECT_FALSE(RelayConfig::fromJson("[]"));
    EXPECT_FALSE(RelayConfig::fromJson(R"({"allowed_endpoints":[{"mac":"ff:ff:ff:ff:ff:ff"}]})"));
    EXPECT_FALSE(RelayConfig::fromJson(R"({"allowed_endpoints":[{"mac":"nope"}]})"));
    EXPECT_FALSE(RelayConfig::fromJson(R"({"limits":{"wakes_per_minute_per_controller":100000}})"));
    EXPECT_FALSE(RelayConfig::fromJson(R"({"allowed_endpoint":[]})"));  // unknown key (typo) is an error
    EXPECT_TRUE(RelayConfig::fromJson("{}")->allowed.empty());          // default: nothing may be woken
}
