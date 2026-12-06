#include <gtest/gtest.h>

#include <random>

#include "remotewm/session/reconnect.h"

using namespace remotewm::session;
using F = FailureCategory;
using A = ReconnectAction;

namespace {
ReconnectScheduler fixed(double u, ReconnectPolicy p = {}) {
    return ReconnectScheduler(std::move(p), [u] { return u; });
}
}  // namespace

TEST(Reconnect, BaseScheduleMatchesDesign) {
    ReconnectPolicy p;
    const int expected[] = {500, 1000, 2000, 4000, 8000, 15000, 30000, 60000, 60000, 60000};
    for (int i = 0; i < 10; ++i) EXPECT_EQ(baseDelay(p, i + 1).count(), expected[i]) << i;
    EXPECT_EQ(baseDelay(p, 0).count(), 500);
    EXPECT_EQ(baseDelay(p, 1000000).count(), 60000);

    // u = 0.5 => zero jitter => exact schedule.
    auto s = fixed(0.5);
    for (int i = 0; i < 10; ++i) {
        auto d = s.onFailure(F::NetworkUnavailable, Millis{0});
        EXPECT_EQ(d.action, A::Retry);
        EXPECT_EQ(d.attempt, i + 1);
        EXPECT_EQ(d.delay.count(), expected[i]);
    }
    EXPECT_EQ(s.attempts(), 10);
}

TEST(Reconnect, JitterStaysWithinBoundsAndIsCapped) {
    ReconnectPolicy p;
    std::mt19937_64 eng(1234);
    ReconnectScheduler s(p, [&] { return std::uniform_real_distribution<double>(0.0, 1.0)(eng); });
    bool sawDifferent = false;
    for (int i = 1; i <= 500; ++i) {
        auto d = s.onFailure(F::NetworkUnavailable, Millis{i});
        ASSERT_TRUE(isRetry(d.action));
        const double base = static_cast<double>(baseDelay(p, i).count());
        EXPECT_GE(static_cast<double>(d.delay.count()), base * (1.0 - p.jitterFraction) - 1.0) << i;
        EXPECT_LE(static_cast<double>(d.delay.count()), base * (1.0 + p.jitterFraction) + 1.0) << i;
        EXPECT_LE(d.delay, p.maxDelay);  // hard bound, jitter included
        EXPECT_GE(d.delay, p.minDelay);
        if (d.delay.count() != baseDelay(p, i).count()) sawDifferent = true;
    }
    EXPECT_TRUE(sawDifferent);

    // Extremes of the RNG, including out-of-contract values, stay bounded.
    for (double u : {0.0, 0.999999, 1.0, 5.0, -3.0, std::nan("")}) {
        auto e = fixed(u);
        for (int i = 0; i < 12; ++i) {
            auto d = e.onFailure(F::NetworkUnavailable, Millis{0});
            EXPECT_LE(d.delay.count(), 60000);
            EXPECT_GE(d.delay.count(), 100);
        }
    }
    EXPECT_EQ(fixed(0.0).onFailure(F::NetworkUnavailable, Millis{0}).delay.count(), 400);
    EXPECT_EQ(fixed(1.0).onFailure(F::NetworkUnavailable, Millis{0}).delay.count(), 600);
    // Default RNG works too.
    ReconnectScheduler def;
    auto d = def.onFailure(F::NetworkUnavailable, Millis{0});
    EXPECT_GE(d.delay.count(), 400);
    EXPECT_LE(d.delay.count(), 600);
}

TEST(Reconnect, StopConditions) {
    struct Case {
        F category;
        A action;
    };
    for (const Case& c : {Case{F::CredentialRejected, A::StopAuthRequired},
                          Case{F::CertificateChanged, A::StopIdentityBlocked},
                          Case{F::ProtocolIncompatible, A::Stop}, Case{F::UserDisconnect, A::Stop},
                          Case{F::RemoteLogout, A::Stop}}) {
        auto s = fixed(0.5);
        (void)s.onFailure(F::NetworkUnavailable, Millis{0});
        auto d = s.onFailure(c.category, Millis{10});
        EXPECT_EQ(d.action, c.action) << toString(c.category);
        EXPECT_EQ(d.delay.count(), 0);
        EXPECT_EQ(d.attempt, 0);
        EXPECT_FALSE(d.reason.empty());
        EXPECT_TRUE(s.stopped());
        EXPECT_EQ(s.totalAttempts(), 1);  // a stop is not an attempt
        // Latched: a later transient failure must not restart credential replay.
        auto later = s.onFailure(F::NetworkUnavailable, Millis{20});
        EXPECT_FALSE(isRetry(later.action)) << toString(c.category);
        EXPECT_EQ(s.totalAttempts(), 1);
        // Explicit user resolution clears it and restarts the schedule.
        s.reset();
        auto fresh = s.onFailure(F::NetworkUnavailable, Millis{30});
        EXPECT_EQ(fresh.action, A::Retry);
        EXPECT_EQ(fresh.attempt, 1);
        EXPECT_EQ(fresh.delay.count(), 500);
    }
}

TEST(Reconnect, RetryCategories) {
    auto s = fixed(0.5);
    EXPECT_EQ(s.onFailure(F::HostSleeping, Millis{0}).action, A::WakeThenRetry);
    EXPECT_EQ(s.onFailure(F::WorkerCrashed, Millis{0}).action, A::Retry);
    auto busy = s.onFailure(F::ServerBusy, Millis{0});
    EXPECT_EQ(busy.action, A::Retry);
    EXPECT_GE(busy.delay.count(), 30000);  // slow retry with visible reason
    EXPECT_EQ(busy.reason, "Server busy");

    ReconnectPolicy p;
    p.newSessionAfterRemoteLogout = true;
    EXPECT_EQ(fixed(0.5, p).onFailure(F::RemoteLogout, Millis{0}).action, A::Retry);

    p = {};
    p.enabled = false;
    EXPECT_EQ(fixed(0.5, p).onFailure(F::NetworkUnavailable, Millis{0}).action, A::Stop);
}

TEST(Reconnect, AttemptAccountingAndExhaustion) {
    ReconnectPolicy p;
    p.maxAttempts = 3;
    auto s = fixed(0.5, p);
    for (int i = 1; i <= 3; ++i) {
        auto d = s.onFailure(F::NetworkUnavailable, Millis{0});
        EXPECT_EQ(d.action, A::Retry);
        EXPECT_EQ(d.attempt, i);
    }
    auto d = s.onFailure(F::NetworkUnavailable, Millis{0});
    EXPECT_EQ(d.action, A::StopExhausted);
    EXPECT_TRUE(s.stopped());
    EXPECT_EQ(s.attempts(), 3);
    EXPECT_EQ(s.totalAttempts(), 3);
    EXPECT_EQ(s.onFailure(F::NetworkUnavailable, Millis{0}).action, A::Stop);
}

TEST(Reconnect, ResetsOnlyAfterStableConnection) {
    auto s = fixed(0.5);
    for (int i = 0; i < 4; ++i) (void)s.onFailure(F::NetworkUnavailable, Millis{0});
    EXPECT_EQ(s.attempts(), 4);

    // Flapping: connected for 5 s only -> backoff continues where it left off.
    s.onConnected(Millis{100000});
    auto d = s.onFailure(F::NetworkUnavailable, Millis{105000});
    EXPECT_EQ(d.attempt, 5);
    EXPECT_EQ(d.delay.count(), 8000);

    // Stable for >= stableInterval -> schedule restarts at 0.5 s.
    s.onConnected(Millis{200000});
    d = s.onFailure(F::NetworkUnavailable, Millis{200000 + 30000});
    EXPECT_EQ(d.attempt, 1);
    EXPECT_EQ(d.delay.count(), 500);
    EXPECT_EQ(s.totalAttempts(), 6);

    // A second failure without reconnecting does not reset again.
    d = s.onFailure(F::NetworkUnavailable, Millis{900000});
    EXPECT_EQ(d.attempt, 2);
}

TEST(Reconnect, DegenerateSchedule) {
    ReconnectPolicy p;
    p.schedule.clear();
    auto d = fixed(0.5, p).onFailure(F::NetworkUnavailable, Millis{0});
    EXPECT_EQ(d.delay, p.maxDelay);
    p = {};
    p.schedule = {Millis{1}};
    EXPECT_EQ(fixed(0.5, p).onFailure(F::NetworkUnavailable, Millis{0}).delay, p.minDelay);
}
