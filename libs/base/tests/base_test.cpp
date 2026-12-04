#include <gtest/gtest.h>

#include "rws/base/ids.h"
#include "rws/base/log.h"
#include "rws/base/result.h"

TEST(Uuid, RoundTrip) {
    const auto id = rws::EndpointId::generate();
    EXPECT_FALSE(id.isNil());
    const auto parsed = rws::EndpointId::parse(id.toString());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, id);
    EXPECT_EQ(rws::Uuid::fromBytes(id.value.toBytes()), id.value);
    EXPECT_FALSE(rws::Uuid::parse("not-a-uuid").has_value());
}

TEST(Result, Fail) {
    rws::Result<int> r = rws::fail(rws::ErrorCode::Unsupported, "nope");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, rws::ErrorCode::Unsupported);
}

TEST(Log, StructuredAndEscaped) {
    std::string captured;
    rws::log::setSink([&](auto, auto, auto, const std::string& line) { captured = line; });
    rws::log::info("test", "thing.happened", {{"k", "a\"b"}, {"n", 3}});
    rws::log::setSink({});
    EXPECT_NE(captured.find("\"event\":\"thing.happened\""), std::string::npos);
    EXPECT_NE(captured.find("a\\\"b"), std::string::npos);
    EXPECT_NE(captured.find("\"n\":\"3\""), std::string::npos);
}
