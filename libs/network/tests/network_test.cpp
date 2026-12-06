#include <gtest/gtest.h>

#include <atomic>
#include <future>

#include "remotewm/base/net.h"
#include "remotewm/base/posix.h"
#include "remotewm/network/address_selection.h"
#include "remotewm/network/async_runner.h"
#include "remotewm/network/probe.h"
#include "remotewm/network/reachability.h"

using namespace remotewm;
using namespace remotewm::network;
using namespace std::chrono_literals;
using S = ReachabilityState;
using A = ReachabilityAction;

namespace {
struct TcpListener {
    int fd = -1;
    std::uint16_t port = 0;
    explicit TcpListener(bool doListen = true) {
        fd = remotewm::posix::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
        remotewm::net::SockLen len = sizeof a;
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        if (doListen) {
            EXPECT_EQ(::listen(fd, 8), 0);
        }
    }
    ~TcpListener() { remotewm::net::closeSocket(fd); }
};

struct FakeClock {
    ReachabilityMachine::TimePoint t{};
    void advance(std::chrono::milliseconds d) { t += d; }
    ReachabilityMachine::NowFn fn() {
        return [this] { return t; };
    }
};
}  // namespace

TEST(Probe, ConnectsToListener) {
    TcpListener l;
    auto r = tcpProbe("127.0.0.1", l.port, {.timeout = 1000ms, .numericHostOnly = true});
    ASSERT_TRUE(r);
    EXPECT_EQ(r->outcome, ProbeOutcome::Connected);
    EXPECT_TRUE(r->serviceReachable());
    EXPECT_EQ(r->resolvedAddress, "127.0.0.1");
}

TEST(Probe, ClosedPortIsRefusedNotReachable) {
    TcpListener bound(false);  // bound but not listening: connect gets RST
    auto r = tcpProbe("127.0.0.1", bound.port, {.timeout = 1000ms, .numericHostOnly = true});
    ASSERT_TRUE(r);
    EXPECT_EQ(r->outcome, ProbeOutcome::Refused);
    EXPECT_FALSE(r->serviceReachable());
    EXPECT_TRUE(r->hostAlive());
}

TEST(Probe, InvalidInputAndResolveFailure) {
    EXPECT_EQ(tcpProbe("", 22).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(tcpProbe("127.0.0.1", 0).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(tcpProbe("127.0.0.1", 22, {.timeout = 0ms}).error().code, ErrorCode::InvalidArgument);
    auto r = tcpProbe("not a hostname", 22, {.timeout = 500ms, .numericHostOnly = true});
    ASSERT_TRUE(r);
    EXPECT_EQ(r->outcome, ProbeOutcome::ResolveFailed);
}

TEST(Probe, AsyncRunnerDeliversResult) {
    TcpListener l;
    AsyncRunner runner(2);
    std::promise<Result<ProbeResult>> p;
    auto f = p.get_future();
    ASSERT_TRUE(probeAsync(runner, "127.0.0.1", l.port, {.timeout = 1000ms, .numericHostOnly = true},
                           [&](Result<ProbeResult> r) { p.set_value(std::move(r)); }));
    ASSERT_EQ(f.wait_for(5s), std::future_status::ready);
    auto r = f.get();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->outcome, ProbeOutcome::Connected);
}

TEST(AsyncRunner, BoundedQueueAndShutdown) {
    AsyncRunner runner(1, 2);
    std::promise<void> gate;
    auto gateF = gate.get_future().share();
    std::promise<void> started;
    ASSERT_TRUE(runner.post([&] {
        started.set_value();
        gateF.wait();
    }));
    started.get_future().wait();
    std::atomic<int> ran{0};
    ASSERT_TRUE(runner.post([&] { ++ran; }));
    ASSERT_TRUE(runner.post([&] { ++ran; }));
    EXPECT_EQ(runner.post([&] { ++ran; }).error().code, ErrorCode::ResourceExhausted);
    gate.set_value();
    for (int i = 0; i < 200 && ran < 2; ++i)
        std::this_thread::sleep_for(5ms);
    EXPECT_EQ(ran, 2);
    runner.shutdown();
    EXPECT_EQ(runner.post([] {}).error().code, ErrorCode::Cancelled);
}

// ---- state machine table tests -------------------------------------------------

enum class Ev { RequestProbe, RequestWake, ProbeOk, ProbeFail, PacketSent, PacketFailed, Tick, Cancel };

TEST(Reachability, TransitionTable) {
    struct Row {
        std::vector<Ev> setup;
        Ev event;
        S expected;
        std::vector<A> actions;
    };
    const std::vector<Row> table = {
        {{}, Ev::RequestProbe, S::Probing, {A::Probe}},
        {{}, Ev::ProbeOk, S::Reachable, {}},
        {{}, Ev::ProbeFail, S::Unreachable, {}},
        {{}, Ev::RequestWake, S::Waking, {A::SendWakePacket}},
        {{}, Ev::PacketSent, S::Unknown, {}},
        {{}, Ev::Tick, S::Unknown, {}},
        {{Ev::RequestProbe}, Ev::ProbeOk, S::Reachable, {}},
        {{Ev::RequestProbe}, Ev::ProbeFail, S::Unreachable, {}},
        {{Ev::ProbeOk}, Ev::ProbeFail, S::Unreachable, {}},
        {{Ev::ProbeOk}, Ev::RequestWake, S::Reachable, {}},
        {{Ev::ProbeFail}, Ev::RequestWake, S::Waking, {A::SendWakePacket}},
        // WOL-002: a sent packet never means awake.
        {{Ev::RequestWake}, Ev::PacketSent, S::Waking, {}},
        {{Ev::RequestWake}, Ev::PacketFailed, S::WakeSendFailed, {}},
        {{Ev::RequestWake, Ev::PacketSent}, Ev::PacketFailed, S::Waking, {}},
        {{Ev::RequestWake}, Ev::RequestWake, S::Waking, {}},
        {{Ev::RequestWake}, Ev::RequestProbe, S::Waking, {}},
        {{Ev::RequestWake, Ev::PacketSent}, Ev::ProbeFail, S::Waking, {}},
        {{Ev::RequestWake, Ev::PacketSent}, Ev::ProbeOk, S::Reachable, {}},
        {{Ev::RequestWake}, Ev::Tick, S::Waking, {}},
        {{Ev::RequestWake}, Ev::Cancel, S::Unreachable, {}},
        {{Ev::RequestWake, Ev::PacketFailed}, Ev::ProbeFail, S::WakeSendFailed, {}},
        {{Ev::RequestWake, Ev::PacketFailed}, Ev::RequestWake, S::Waking, {A::SendWakePacket}},
        {{Ev::RequestWake, Ev::PacketFailed}, Ev::ProbeOk, S::Reachable, {}},
    };
    int rowNo = 0;
    for (const auto& row : table) {
        FakeClock clock;
        ReachabilityMachine m({}, clock.fn());
        auto apply = [&](Ev e) -> ReachabilityMachine::Actions {
            switch (e) {
                case Ev::RequestProbe:
                    return m.requestProbe();
                case Ev::RequestWake:
                    return m.requestWake();
                case Ev::ProbeOk:
                    return m.onProbeResult(true);
                case Ev::ProbeFail:
                    return m.onProbeResult(false);
                case Ev::PacketSent:
                    return m.onWakePacketResult(true);
                case Ev::PacketFailed:
                    return m.onWakePacketResult(false);
                case Ev::Tick:
                    return m.tick();
                case Ev::Cancel:
                    m.cancelWake();
                    return {};
            }
            return {};
        };
        for (auto e : row.setup)
            apply(e);
        auto actions = apply(row.event);
        EXPECT_EQ(m.state(), row.expected) << "row " << rowNo << " got " << toString(m.state());
        EXPECT_EQ(actions, row.actions) << "row " << rowNo;
        ++rowNo;
    }
}

TEST(Reachability, WakeScheduleBackoffResendAndTimeout) {
    FakeClock clock;
    WakePolicy policy;
    policy.totalWindow = 30s;
    policy.firstProbeDelay = 2s;
    policy.probeInterval = 2s;
    policy.probeBackoff = 2.0;
    policy.maxProbeInterval = 8s;
    policy.packetResendInterval = 10s;
    policy.maxPacketBursts = 2;
    ASSERT_TRUE(policy.validate());
    ReachabilityMachine m(policy, clock.fn());
    const auto t0 = clock.t;

    EXPECT_EQ(m.requestWake(), (std::vector<A>{A::SendWakePacket}));
    m.onWakePacketResult(true);
    EXPECT_EQ(m.state(), S::Waking);
    EXPECT_EQ(*m.nextDeadline(), t0 + 2s);
    EXPECT_TRUE(m.tick().empty());  // too early

    std::vector<std::pair<int, std::vector<A>>> seen;  // (second, actions)
    for (int sec = 1; sec <= 31 && m.state() == S::Waking; ++sec) {
        clock.advance(1s);
        auto a = m.tick();
        if (!a.empty()) {
            seen.emplace_back(sec, a);
            for (auto act : a) {
                if (act == A::Probe)
                    m.onProbeResult(false);
                if (act == A::SendWakePacket)
                    m.onWakePacketResult(true);
            }
        }
    }
    // probes at 2, 4 (2s), 8 (4s), 16 (8s), 24 (8s, capped); single resend at 10 (maxPacketBursts=2)
    const std::vector<std::pair<int, std::vector<A>>> want = {{2, {A::Probe}},  {4, {A::Probe}},
                                                              {8, {A::Probe}},  {10, {A::SendWakePacket}},
                                                              {16, {A::Probe}}, {24, {A::Probe}}};
    EXPECT_EQ(seen, want);
    EXPECT_EQ(m.state(), S::WakeTimedOut);
    EXPECT_EQ(m.wakeBurstsSent(), 2);
    EXPECT_EQ(m.wakeProbesFailed(), 5);
    EXPECT_FALSE(m.nextDeadline().has_value());
    // A late success is still honoured.
    m.onProbeResult(true);
    EXPECT_EQ(m.state(), S::Reachable);
}

TEST(Reachability, WakeSuccessRecordsDurationAndDefaultWindow) {
    FakeClock clock;
    ReachabilityMachine m({}, clock.fn());
    m.requestWake();
    m.onWakePacketResult(true);
    clock.advance(17s);
    m.tick();
    m.onProbeResult(true);
    EXPECT_EQ(m.state(), S::Reachable);
    EXPECT_EQ(*m.lastWakeDuration(), 17s);

    ReachabilityMachine m2({}, clock.fn());
    m2.requestWake();
    clock.advance(119s);
    m2.tick();
    EXPECT_EQ(m2.state(), S::Waking);
    clock.advance(1s);
    m2.tick();
    EXPECT_EQ(m2.state(), S::WakeTimedOut);  // default 120 s (§18.4)
}

TEST(Reachability, PolicyValidation) {
    WakePolicy p;
    EXPECT_TRUE(p.validate());
    p.totalWindow = 0ms;
    EXPECT_FALSE(p.validate());
    p = {};
    p.probeBackoff = 0.5;
    EXPECT_FALSE(p.validate());
    p = {};
    p.maxPacketBursts = 0;
    EXPECT_FALSE(p.validate());
}

// ---- address selection -----------------------------------------------------------

TEST(AddressSelection, OrdersOverlayThenOnLinkLanThenDnsThenOffLinkLan) {
    std::vector<AddressCandidate> in = {
        {"build.example.internal", AddressKind::Dns}, {"10.9.0.5", AddressKind::Lan},
        {"192.168.1.20", AddressKind::Lan},           {"100.64.0.7", AddressKind::Overlay},
        {"192.168.1.20", AddressKind::Lan},           {"100.64.0.8", AddressKind::Overlay}};
    auto subnets = std::vector<LocalSubnet>{*LocalSubnet::parse("192.168.1.10/24")};
    auto out = orderCandidates(in, subnets);
    std::vector<std::string> hosts;
    for (auto& c : out)
        hosts.push_back(c.host);
    EXPECT_EQ(hosts, (std::vector<std::string>{"100.64.0.7", "100.64.0.8", "192.168.1.20", "build.example.internal",
                                               "10.9.0.5"}));
    EXPECT_FALSE(LocalSubnet::parse("192.168.1.10/33"));
    EXPECT_FALSE(LocalSubnet::parse("192.168.1.10"));
    EXPECT_TRUE(LocalSubnet::parse("0.0.0.0/0")->contains(0x01020304));
    EXPECT_TRUE(localSubnets().has_value());
}

TEST(AddressSelection, PicksFirstReachableInPolicyOrder) {
    std::vector<AddressCandidate> in = {
        {"host.example", AddressKind::Dns}, {"192.168.1.20", AddressKind::Lan}, {"100.64.0.7", AddressKind::Overlay}};
    std::vector<std::string> probed;
    ProbeFn fake = [&](const std::string& host, std::uint16_t port, const ProbeOptions&) -> Result<ProbeResult> {
        EXPECT_EQ(port, 3389);
        probed.push_back(host);
        ProbeResult r;
        r.outcome = host == "192.168.1.20" ? ProbeOutcome::Connected : ProbeOutcome::TimedOut;
        return r;
    };
    auto sel = selectAddress(in, {*LocalSubnet::parse("192.168.1.1/24")}, 3389, {}, fake);
    ASSERT_TRUE(sel);
    EXPECT_EQ(sel->candidate.host, "192.168.1.20");
    EXPECT_EQ(sel->attempts, 2u);
    EXPECT_EQ(probed, (std::vector<std::string>{"100.64.0.7", "192.168.1.20"}));

    ProbeFn none = [](const std::string&, std::uint16_t, const ProbeOptions&) -> Result<ProbeResult> {
        ProbeResult r;
        r.outcome = ProbeOutcome::Refused;  // host alive is NOT service reachable
        return r;
    };
    EXPECT_EQ(selectAddress(in, {}, 3389, {}, none).error().code, ErrorCode::Unavailable);
    EXPECT_EQ(selectAddress({}, {}, 3389, {}, none).error().code, ErrorCode::InvalidArgument);
}

TEST(AddressSelection, RealProbeAgainstLoopbackListener) {
    TcpListener closed(false), open;
    // Both on loopback but different ports cannot be expressed per-candidate; use the open port
    // and verify the real probe path end to end.
    auto sel =
        selectAddress({{"127.0.0.1", AddressKind::Lan}}, {}, open.port, {.timeout = 1000ms, .numericHostOnly = true});
    ASSERT_TRUE(sel);
    EXPECT_EQ(sel->probe.outcome, ProbeOutcome::Connected);
    EXPECT_FALSE(selectAddress({{"127.0.0.1", AddressKind::Lan}}, {}, closed.port,
                               {.timeout = 1000ms, .numericHostOnly = true}));
}
