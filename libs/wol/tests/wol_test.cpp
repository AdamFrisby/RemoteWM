#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "remotewm/base/net.h"
#include "remotewm/base/posix.h"
#include "remotewm/wol/mac.h"
#include "remotewm/wol/packet.h"
#include "remotewm/wol/sender.h"

using namespace remotewm;
using namespace remotewm::wol;

namespace {
struct UdpListener {
    int fd = -1;
    std::uint16_t port = 0;
    UdpListener() {
        fd = remotewm::posix::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
        remotewm::net::SockLen len = sizeof a;
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
    }
    ~UdpListener() { remotewm::net::closeSocket(fd); }
    std::vector<std::uint8_t> recv(int timeoutMs = 2000) {
        auto p = remotewm::net::pollFd(fd, POLLIN);
        if (remotewm::net::poll(&p, 1, timeoutMs) <= 0)
            return {};
        std::vector<std::uint8_t> buf(512);
        auto n = remotewm::net::recvSome(fd, buf.data(), buf.size());
        buf.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        return buf;
    }
};
}  // namespace

TEST(Mac, ParsesAcceptedFormats) {
    const MacAddress want{{0x00, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e}};
    for (auto s : {"00:1a:2b:3c:4d:5e", "00-1A-2B-3C-4D-5E", "001a.2b3c.4d5e", "001A2B3C4D5E"}) {
        auto m = MacAddress::parse(s);
        ASSERT_TRUE(m.has_value()) << s;
        EXPECT_EQ(*m, want) << s;
    }
    EXPECT_EQ(want.toString(), "00:1a:2b:3c:4d:5e");
}

TEST(Mac, RejectsMalformed) {
    for (auto s : {"", "00:1a:2b:3c:4d", "00:1a:2b:3c:4d:5e:6f", "00:1a:2b:3c:4d:5g", "00:1a-2b:3c:4d:5e",
                   "001a2b3c4d5", "0:1a:2b:3c:4d:5e0", "00:1a:2b:3c:4d:5e ", "001a:2b3c:4d5e", "00 1a 2b 3c 4d 5e",
                   "001a.2b3c.4d5", "::::::::::::::::: "}) {
        auto m = MacAddress::parse(s);
        EXPECT_FALSE(m.has_value()) << s;
        if (!m) {
            EXPECT_EQ(m.error().code, ErrorCode::InvalidArgument);
        }
    }
}

TEST(Mac, WakeTargetValidation) {
    EXPECT_FALSE(MacAddress{}.validateWakeTarget());
    EXPECT_FALSE(MacAddress::parse("ff:ff:ff:ff:ff:ff")->validateWakeTarget());
    EXPECT_FALSE(MacAddress::parse("01:00:5e:00:00:01")->validateWakeTarget());
    EXPECT_TRUE(MacAddress::parse("02:00:5e:00:00:01")->validateWakeTarget());
}

TEST(Packet, GoldenBytes) {
    auto mac = *MacAddress::parse("01:23:45:67:89:ab");
    auto p = buildMagicPacket(mac);
    ASSERT_EQ(p.size(), 102u);
    std::vector<std::uint8_t> golden(6, 0xFF);
    const std::uint8_t m[6] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab};
    for (int i = 0; i < 16; ++i)
        golden.insert(golden.end(), m, m + 6);
    EXPECT_EQ(p, golden);
    // spot-check absolute offsets so the golden construction itself cannot hide a bug
    EXPECT_EQ(p[0], 0xFF);
    EXPECT_EQ(p[5], 0xFF);
    EXPECT_EQ(p[6], 0x01);
    EXPECT_EQ(p[11], 0xab);
    EXPECT_EQ(p[96], 0x01);
    EXPECT_EQ(p[101], 0xab);
    EXPECT_TRUE(isMagicPacketFor(p, mac));
    EXPECT_FALSE(isMagicPacketFor(p, *MacAddress::parse("01:23:45:67:89:ac")));
}

TEST(Packet, SecureOn) {
    auto mac = *MacAddress::parse("01:23:45:67:89:ab");
    auto pw = SecureOnPassword::parse("de:ad:be:ef:00:01");
    ASSERT_TRUE(pw);
    auto p = buildMagicPacket(mac, *pw);
    ASSERT_EQ(p.size(), 108u);
    EXPECT_THAT(std::vector<std::uint8_t>(p.begin() + 102, p.end()),
                testing::ElementsAre(0xde, 0xad, 0xbe, 0xef, 0x00, 0x01));
    auto pw4 = SecureOnPassword::parse("10.0.255.1");
    ASSERT_TRUE(pw4);
    auto p4 = buildMagicPacket(mac, *pw4);
    ASSERT_EQ(p4.size(), 106u);
    EXPECT_THAT(std::vector<std::uint8_t>(p4.begin() + 102, p4.end()), testing::ElementsAre(10, 0, 255, 1));
    EXPECT_FALSE(SecureOnPassword::parse("10.0.256.1"));
    EXPECT_FALSE(SecureOnPassword::parse("hunter2"));
    EXPECT_FALSE(SecureOnPassword::parse("1.2.3.4.5"));
}

TEST(Sender, LoopbackCaptureProvesEmission) {
    UdpListener l;
    WakeRequest r;
    r.mac = *MacAddress::parse("02:11:22:33:44:55");
    r.interfaceBroadcasts = false;
    r.explicitTargets = {UdpTarget{"127.0.0.1", l.port, {}}};
    r.burst = {3, std::chrono::milliseconds(50)};
    int sleeps = 0;
    auto rep = sendWake(r, [&](std::chrono::milliseconds d) {
        ++sleeps;
        EXPECT_EQ(d.count(), 50);
    });
    ASSERT_TRUE(rep) << rep.error().message;
    EXPECT_EQ(rep->packetsSent, 3);
    EXPECT_EQ(rep->packetsFailed, 0);
    EXPECT_EQ(rep->burstsCompleted, 3);
    EXPECT_EQ(sleeps, 2);
    for (int i = 0; i < 3; ++i) {
        auto got = l.recv();
        EXPECT_EQ(got, buildMagicPacket(r.mac)) << "datagram " << i;
    }
}

TEST(Sender, SecureOnAndPortsExpansion) {
    UdpListener l;
    WakeRequest r;
    r.mac = *MacAddress::parse("02:11:22:33:44:55");
    r.secureOn = *SecureOnPassword::parse("aa:bb:cc:dd:ee:ff");
    r.interfaceBroadcasts = false;
    r.ports = {l.port};
    r.extraAddresses = {"127.0.0.1", "127.0.0.1"};
    auto targets = resolveTargets(r);
    ASSERT_TRUE(targets);
    EXPECT_EQ(targets->size(), 1u);  // deduplicated
    auto rep = sendOnce(r);
    ASSERT_TRUE(rep);
    auto got = l.recv();
    ASSERT_EQ(got.size(), 108u);
    EXPECT_TRUE(isMagicPacketFor(got, r.mac));
}

TEST(Sender, RejectsBadInput) {
    WakeRequest r;
    r.interfaceBroadcasts = false;
    r.explicitTargets = {UdpTarget{"127.0.0.1", 9, {}}};
    r.mac = MacAddress{};  // zero
    EXPECT_EQ(sendOnce(r).error().code, ErrorCode::InvalidArgument);
    r.mac = *MacAddress::parse("02:11:22:33:44:55");
    r.burst.bursts = 0;
    EXPECT_EQ(sendWake(r).error().code, ErrorCode::InvalidArgument);
    r.burst = {};
    r.extraAddresses = {"example.com"};
    EXPECT_EQ(sendOnce(r).error().code, ErrorCode::InvalidArgument);
    r.extraAddresses.clear();
    r.interfaceName = "remotewm-nonexistent0";
    EXPECT_EQ(sendOnce(r).error().code, ErrorCode::NotFound);
    r.interfaceName.clear();
    r.explicitTargets.clear();
    r.ports = {};
    EXPECT_EQ(sendOnce(r).error().code, ErrorCode::Unavailable);
}

TEST(Sender, InterfaceEnumerationAndDefaultTargets) {
    auto ifaces = enumerateBroadcastInterfaces();
    ASSERT_TRUE(ifaces);
    for (const auto& i : *ifaces) {
        EXPECT_NE(i.name, "lo");
        EXPECT_FALSE(i.broadcastAddress.empty());
    }
    WakeRequest r;
    r.mac = *MacAddress::parse("02:11:22:33:44:55");
    auto targets = resolveTargets(r);
    if (ifaces->empty()) {
        EXPECT_EQ(targets.error().code, ErrorCode::Unavailable);
    } else {
        ASSERT_TRUE(targets);
        EXPECT_EQ(targets->size() % 2, 0u);  // ports 9 and 7 per broadcast address
        EXPECT_EQ((*targets)[0].port, 9);
        EXPECT_EQ((*targets)[1].port, 7);
    }
}
