#include "remotewm/domain/audit.h"

#include <gtest/gtest.h>

using namespace remotewm;
using namespace remotewm::domain;

TEST(Audit, TypeNamesRoundTrip) {
    for (int i = 0; i <= static_cast<int>(AuditEventType::PolicyChanged); ++i) {
        const auto t = static_cast<AuditEventType>(i);
        const auto name = toString(t);
        EXPECT_NE(name, "unknown");
        EXPECT_EQ(auditEventTypeFromString(name), t);
    }
    EXPECT_FALSE(auditEventTypeFromString("keystroke.logged"));
}

TEST(Audit, MetadataOnly) {
    AuditEvent e = makeAuditEvent(AuditEventType::ClipboardCrossedTrustZone, 1000);
    // Content-bearing keys are refused and not stored.
    for (const char* key : {"text", "content", "payload", "password", "keys", "clipboard", "screenshot"}) {
        auto s = addDetail(e, key, "x");
        ASSERT_FALSE(s) << key;
        EXPECT_EQ(s.error().code, ErrorCode::InvalidArgument);
    }
    EXPECT_TRUE(e.detail.empty());
    EXPECT_TRUE(addDetail(e, "format", "text/plain"));
    EXPECT_FALSE(addDetail(e, "reason", std::string(kMaxAuditDetailValue + 1, 'a')));
    EXPECT_TRUE(validate(e));
    e.detail["payload"] = "smuggled";
    EXPECT_FALSE(validate(e));
}

TEST(Audit, JsonRoundTripAndHelpers) {
    const auto ep = EndpointId::generate();
    AuditEvent e = clipboardCrossingEvent(42, ep, "work", "personal", "text/plain", 128, AuditOutcome::Denied);
    e.sessionId = SessionId::generate();
    const auto j = toJson(e);
    EXPECT_EQ(j["type"], "clipboard.crossed_trust_zone");
    EXPECT_EQ(j["outcome"], "denied");
    EXPECT_EQ(j["detail"]["byte_count"], "128");
    EXPECT_EQ(j["detail"]["source_zone"], "work");
    auto back = auditEventFromJson(j);
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, e);

    auto id = identityChangedEvent(7, ep, "aa:bb", "cc:dd");
    EXPECT_EQ(id.type, AuditEventType::IdentityChanged);
    EXPECT_EQ(id.detail.at("previous_fingerprint"), "aa:bb");
    auto pw = powerCommandEvent(8, ep, "restart", AuditOutcome::Success);
    EXPECT_EQ(pw.detail.at("power_action"), "restart");

    auto smuggled = j;
    smuggled["detail"]["clipboard_text"] = "secret";
    EXPECT_FALSE(auditEventFromJson(smuggled));
    EXPECT_FALSE(auditEventFromJson(nlohmann::json::parse(R"({"type":"nope"})")));
    EXPECT_FALSE(auditEventFromJson(nlohmann::json::parse(R"({"type":"endpoint.wake","endpoint_id":"x"})")));
}
