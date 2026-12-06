#include <gtest/gtest.h>

#include "remotewm/stream/quic_transport.h"
#include "remotewm/stream/udp_transport.h"
#include "test_support.h"

using namespace remotewm::stream;

namespace {
std::vector<std::uint8_t> psk(std::uint8_t v) {
    return std::vector<std::uint8_t>(32, v);
}

void exchange(Transport& srv, Transport& cli) {
    std::vector<std::vector<std::uint8_t>> atSrv, atCli;
    srv.setHandler([&](std::span<const std::uint8_t> m) { atSrv.emplace_back(m.begin(), m.end()); });
    cli.setHandler([&](std::span<const std::uint8_t> m) { atCli.emplace_back(m.begin(), m.end()); });
    // The client must speak first for the server to learn it (bespoke) / handshake completes (QUIC).
    ASSERT_TRUE(test::pump({&srv, &cli}, [&] { return srv.established() && cli.established(); }))
        << srv.failure() << " / " << cli.failure();
    std::vector<std::uint8_t> input = {static_cast<std::uint8_t>(MsgType::Input), 1, 2, 3};
    std::vector<std::uint8_t> video(1000, 0x5A);
    video[0] = static_cast<std::uint8_t>(MsgType::Video);
    ASSERT_TRUE(cli.send(Channel::Input, input));
    for (int i = 0; i < 200; ++i)
        ASSERT_TRUE(srv.send(Channel::Video, video, 1 + i / 50));
    ASSERT_TRUE(test::pump({&srv, &cli}, [&] { return atSrv.size() >= 1 && atCli.size() >= 100; }));
    EXPECT_EQ(atSrv[0], input);
    EXPECT_EQ(atCli[0].size(), video.size());
}
}  // namespace

TEST(StreamTransport, UdpHandshakeAndExchange) {
    auto srv = UdpTransport::listen("127.0.0.1", 47811, psk(7));
    ASSERT_TRUE(srv) << srv.error().message;
    auto cli = UdpTransport::connect("127.0.0.1", 47811, psk(7));
    ASSERT_TRUE(cli);
    exchange(**srv, **cli);
}

TEST(StreamTransport, UdpWrongKeyNeverEstablishes) {
    auto srv = UdpTransport::listen("127.0.0.1", 47812, psk(7));
    auto cli = UdpTransport::connect("127.0.0.1", 47812, psk(8));
    ASSERT_TRUE(srv && cli);
    EXPECT_FALSE(
        test::pump({srv->get(), cli->get()}, [&] { return (*srv)->established() || (*cli)->established(); }, 500));
    EXPECT_GT((*srv)->stats().rejected, 0u);
}

TEST(StreamTransport, QuicMutualPinnedAndExchange) {
    const std::string dir = "stream-test-certs-" + std::to_string(getpid());
    test::makeCert(dir, "server");
    test::makeCert(dir, "client");
    QuicOptions so, co;
    so.certFile = dir + "/server.crt";
    so.keyFile = dir + "/server.key";
    co.certFile = dir + "/client.crt";
    co.keyFile = dir + "/client.key";
    so.peerFingerprintSha256 = *certificateFingerprint(co.certFile);
    co.peerFingerprintSha256 = *certificateFingerprint(so.certFile);
    for (bool streams : {false, true}) {
        so.videoStreams = streams;
        auto srv = QuicTransport::listen("127.0.0.1", 47813 + (streams ? 1 : 0), so);
        ASSERT_TRUE(srv) << srv.error().message;
        auto cli = QuicTransport::connect("127.0.0.1", 47813 + (streams ? 1 : 0), co);
        ASSERT_TRUE(cli) << cli.error().message;
        exchange(**srv, **cli);
    }
}

TEST(StreamTransport, QuicWrongPinFails) {
    const std::string dir = "stream-test-certs-" + std::to_string(getpid());
    test::makeCert(dir, "server");
    test::makeCert(dir, "client");
    test::makeCert(dir, "other");
    QuicOptions so, co;
    so.certFile = dir + "/server.crt";
    so.keyFile = dir + "/server.key";
    co.certFile = dir + "/client.crt";
    co.keyFile = dir + "/client.key";
    so.peerFingerprintSha256 = *certificateFingerprint(co.certFile);
    co.peerFingerprintSha256 = *certificateFingerprint(dir + "/other.crt");  // client pins someone else
    auto srv = QuicTransport::listen("127.0.0.1", 47816, so);
    auto cli = QuicTransport::connect("127.0.0.1", 47816, co);
    ASSERT_TRUE(srv && cli);
    test::pump({srv->get(), cli->get()}, [&] { return (*cli)->failed(); }, 1500);
    EXPECT_FALSE((*cli)->established());
    EXPECT_TRUE((*cli)->failed());
}
