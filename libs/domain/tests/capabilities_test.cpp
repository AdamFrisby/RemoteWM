#include <gtest/gtest.h>

#include "remotewm/domain/capabilities.h"

using namespace remotewm;
using namespace remotewm::domain;
using nlohmann::json;

namespace {
// Verbatim from design §9.5.
const char* kExample = R"({
  "session_id": "01JZ...",
  "protocol": "rdp",
  "mode": "Session",
  "video": {"dynamic_resolution": true, "multi_monitor": true, "remote_cursor": true,
            "relative_pointer": true, "max_width": 7680, "max_height": 4320},
  "input": {"unicode_text": true, "physical_scancodes": true, "secure_attention_sequence": "brokered"},
  "clipboard": {"text": true, "html": true, "images": true, "files": false},
  "audio": {"playback": true, "capture": false},
  "session": {"server_side_persistence": "policy-dependent", "suppress_output": true},
  "virtual_desktops": {"enumerate": true, "projection_modes": ["ActiveOnly", "Independent"],
                       "multiple_simultaneous": false, "stable_identity": "provider-session",
                       "requires_companion": true, "changes_physical_console": true},
  "identity": {"encrypted_transport": true, "peer_verified": true}
})";
}  // namespace

TEST(Capabilities, ParsesDesignExampleAndRoundTripsExactly) {
    auto caps = capabilitiesFromJsonText(kExample);
    ASSERT_TRUE(caps) << caps.error().message;
    EXPECT_EQ(caps->protocol, Protocol::Rdp);
    EXPECT_EQ(caps->mode, SessionMode::Session);
    EXPECT_EQ(caps->video.maxWidth, 7680);
    EXPECT_EQ(caps->input.secureAttentionSequence, "brokered");
    EXPECT_FALSE(caps->clipboard.files);
    ASSERT_EQ(caps->virtualDesktops.projectionModes.size(), 2u);
    EXPECT_EQ(caps->virtualDesktops.projectionModes[1], DesktopProjectionMode::Independent);
    EXPECT_TRUE(caps->security.peerVerified);

    // Emitted JSON is structurally identical to the design example.
    EXPECT_EQ(toJson(*caps), json::parse(kExample));
    auto again = capabilitiesFromJson(toJson(*caps));
    ASSERT_TRUE(again);
    EXPECT_EQ(*again, *caps);
}

TEST(Capabilities, DefaultsFailClosedAndRejectBadTypes) {
    auto empty = capabilitiesFromJsonText("{}");
    ASSERT_TRUE(empty);
    EXPECT_EQ(empty->mode, SessionMode::Unknown);
    for (auto f : {Feature::AudioPlayback, Feature::ClipboardText, Feature::DynamicResolution,
                   Feature::SecureAttentionSequence, Feature::ServerSidePersistence, Feature::PeerVerified})
        EXPECT_FALSE(has(*empty, f));

    EXPECT_FALSE(capabilitiesFromJsonText("not json"));
    EXPECT_FALSE(capabilitiesFromJsonText("[]"));
    EXPECT_FALSE(capabilitiesFromJsonText(R"({"audio": {"playback": "yes"}})"));
    EXPECT_FALSE(capabilitiesFromJsonText(R"({"audio": true})"));
    EXPECT_FALSE(capabilitiesFromJsonText(R"({"video": {"max_width": -1}})"));
    EXPECT_FALSE(capabilitiesFromJsonText(R"({"video": {"max_width": 99999999}})"));
    EXPECT_FALSE(capabilitiesFromJsonText(R"({"mode": "Bogus"})"));
    EXPECT_FALSE(capabilitiesFromJsonText(R"({"virtual_desktops": {"projection_modes": ["Sideways"]}})"));
}

TEST(Capabilities, SupportsExplainsUnsupported) {
    RemoteSessionCapabilities vnc;
    vnc.protocol = Protocol::Vnc;
    vnc.mode = SessionMode::ConsoleMirror;
    vnc.clipboard.text = true;

    EXPECT_TRUE(supports(vnc, Feature::ClipboardText));
    EXPECT_TRUE(unsupportedReason(vnc, Feature::ClipboardText).empty());
    auto s = supports(vnc, Feature::AudioPlayback);
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().code, ErrorCode::Unsupported);
    EXPECT_EQ(s.error().message, "Audio playback is not supported by this endpoint mode (vnc, ConsoleMirror)");
    EXPECT_FALSE(supports(vnc, Feature::ProjectionIndependent));
    EXPECT_EQ(featureKey(Feature::ClipboardFiles), "clipboard.files");
}

TEST(Capabilities, MergeBySourceWithProvenance) {
    // Profile exposes no projection; the companion does (§9.7 last paragraph).
    CapabilityLayer protocol{CapabilitySource::ProtocolNegotiated,
                             json::parse(R"({"protocol":"vnc","mode":"ConsoleMirror",
                                 "clipboard":{"text":true},"audio":{"playback":false},
                                 "identity":{"encrypted_transport":true}})")};
    CapabilityLayer companion{CapabilitySource::Companion,
                              json::parse(R"({"audio":{"playback":true},
                                  "virtual_desktops":{"enumerate":true,"projection_modes":["Independent"],
                                                      "requires_companion":true}})")};
    // Given out of order on purpose: sources decide precedence, not call order.
    auto merged = mergeCapabilities({companion, protocol});
    ASSERT_TRUE(merged) << merged.error().message;
    const auto& c = merged->capabilities;
    EXPECT_EQ(c.protocol, Protocol::Vnc);
    EXPECT_TRUE(c.clipboard.text);
    EXPECT_TRUE(c.audio.playback);
    EXPECT_TRUE(has(c, Feature::ProjectionIndependent));
    EXPECT_FALSE(c.audio.capture);

    EXPECT_EQ(merged->sourceOf(Feature::ClipboardText), CapabilitySource::ProtocolNegotiated);
    EXPECT_EQ(merged->sourceOf(Feature::AudioPlayback), CapabilitySource::Companion);
    EXPECT_EQ(merged->sourceOf(Feature::ProjectionIndependent), CapabilitySource::Companion);
    EXPECT_EQ(merged->sourceOf(Feature::AudioCapture), CapabilitySource::Default);
    EXPECT_EQ(merged->provenance.at("mode"), CapabilitySource::ProtocolNegotiated);
    EXPECT_EQ(toString(CapabilitySource::Companion), "companion");

    // A user override beats everything.
    CapabilityLayer user{CapabilitySource::UserOverride, json::parse(R"({"audio":{"playback":false}})")};
    auto m2 = mergeCapabilities({user, companion, protocol});
    ASSERT_TRUE(m2);
    EXPECT_FALSE(m2->capabilities.audio.playback);
    EXPECT_EQ(m2->sourceOf(Feature::AudioPlayback), CapabilitySource::UserOverride);

    // A malformed layer is rejected rather than merged.
    CapabilityLayer bad{CapabilitySource::Companion, json::parse(R"({"audio":{"playback":1}})")};
    EXPECT_FALSE(mergeCapabilities({protocol, bad}));
    EXPECT_TRUE(mergeCapabilities({}));
}

TEST(Capabilities, LostFeaturesAfterReconnect) {
    auto before = capabilitiesFromJsonText(kExample);
    ASSERT_TRUE(before);
    auto after = *before;
    after.audio.playback = false;
    after.virtualDesktops.projectionModes = {DesktopProjectionMode::ActiveOnly};
    auto lost = lostFeatures(*before, after);
    ASSERT_EQ(lost.size(), 2u);
    EXPECT_EQ(lost[0], Feature::AudioPlayback);
    EXPECT_EQ(lost[1], Feature::ProjectionIndependent);
    EXPECT_TRUE(lostFeatures(*before, *before).empty());
}
