#include "remotewm/domain/serialization.h"

#include <gtest/gtest.h>

#include "remotewm/domain/validation.h"

using namespace remotewm;
using namespace remotewm::domain;
using nlohmann::json;

namespace {
// Appendix A.1 rendered as JSON.
const char* kEndpoint = R"({
 "schema_version": 1,
 "endpoint": {
  "id": "0191f9b7-1111-4222-8333-444455556666",
  "name": "Windows Workstation",
  "presentation_alias": "Windows",
  "os_family": "windows",
  "trust_zone": "work",
  "direct_slot": 2,
  "addresses": [
    {"value": "100.96.12.4", "scope": "overlay", "priority": 100},
    {"value": "192.168.20.12", "scope": "lan", "priority": 90}],
  "wake": {"mac": "00:11:22:33:44:55", "relay": "home-linux-relay", "timeout_seconds": 120},
  "profiles": [{
    "name": "RDP session", "protocol": "rdp", "mode": "session",
    "credential_ref": "cred-windows-work",
    "lifecycle": "maintain_while_controller_logged_in",
    "display": {"policy": "stable_canvas", "width": 3840, "height": 2160, "fit": "contain"},
    "security": {"nla_required": true, "certificate": "pin"},
    "clipboard": {"text": "allow", "cross_zone": "prompt"},
    "audio": {"playback": "follow_focus"}}],
  "projections": [{
    "id": "windows-build-desktop", "name": "Windows / Build", "provider": "endpoint_companion",
    "source": {"provider_id": "opaque-provider-id", "fallback_name": "Build", "allow_ordinal_rebind": false},
    "requested_mode": "independent",
    "display": {"policy": "stable_canvas", "width": 2560, "height": 1440},
    "transport": {"protocol": "rfb", "route": "authenticated_companion_tunnel"},
    "lifecycle": {"maintain_while_controller_logged_in": true, "on_ambiguous_source": "unbound"},
    "security": {"projection_permission": "explicit", "shield_on_endpoint_lock": true}}]
 }})";

const char* kTopology = R"({
 "schema_version": 1,
 "topology": {
  "name": "Desk — 49 centre + portraits",
  "match": {"confidence_required": 0.80},
  "displays": [
    {"alias": "left", "identity": "vendor-product-serial", "orientation": "portrait"},
    {"alias": "centre", "identity": "vendor-product-serial", "orientation": "landscape"},
    {"alias": "right", "identity": "vendor-product-serial", "orientation": "portrait"}],
  "zones": [
    {"name": "Left/Full", "display": "left", "rect": [0.0, 0.0, 1.0, 1.0]},
    {"name": "Centre/Main", "display": "centre", "rect": [0.0, 0.0, 0.66, 1.0]},
    {"name": "Centre/Secondary", "display": "centre", "rect": [0.66, 0.0, 0.34, 1.0]},
    {"name": "Right/Full", "display": "right", "rect": [0.0, 0.0, 1.0, 1.0]}]
 }})";

const char* kWorkspace = R"({
 "schema_version": 1,
 "workspace": {
  "name": "Code",
  "direct_slot": 1,
  "policy": {"focus_on_activate": "main-linux", "privacy_mode": false, "layout_locked": true},
  "tiles": [
    {"endpoint": "main-linux", "zone": "Centre/Main", "fit": "contain"},
    {"endpoint": "windows-workstation", "zone": "Centre/Secondary", "fit": "contain"},
    {"endpoint": "gpu-host", "zone": "Left/Full", "fit": "cover", "visibility_priority": "low"},
    {"endpoint": "mac-build", "zone": "Right/Full", "fit": "contain"}]
 }})";

// True when every key/value in `subset` is present and equal in `full` (recursively).
::testing::AssertionResult contains(const json& full, const json& subset, const std::string& path = "") {
    if (subset.is_object()) {
        if (!full.is_object())
            return ::testing::AssertionFailure() << path << " is not an object";
        for (auto it = subset.begin(); it != subset.end(); ++it) {
            if (!full.contains(it.key()))
                return ::testing::AssertionFailure() << path << "." << it.key() << " missing";
            if (auto r = contains(full[it.key()], *it, path + "." + it.key()); !r)
                return r;
        }
        return ::testing::AssertionSuccess();
    }
    if (subset.is_array()) {
        if (!full.is_array() || full.size() != subset.size())
            return ::testing::AssertionFailure() << path << " array size differs";
        for (std::size_t i = 0; i < subset.size(); ++i)
            if (auto r = contains(full[i], subset[i], path + "[" + std::to_string(i) + "]"); !r)
                return r;
        return ::testing::AssertionSuccess();
    }
    if (full != subset)
        return ::testing::AssertionFailure() << path << ": " << full << " != " << subset;
    return ::testing::AssertionSuccess();
}
}  // namespace

TEST(Serialization, EndpointAppendixAImportsAndReExportsSameShape) {
    const json doc = json::parse(kEndpoint);
    auto e = endpointFromJson(doc);
    ASSERT_TRUE(e) << e.error().message;
    EXPECT_EQ(e->name, "Windows Workstation");
    EXPECT_EQ(e->osFamily, OsFamily::Windows);
    EXPECT_EQ(e->directSlot, 2);
    ASSERT_EQ(e->addresses.size(), 2u);
    EXPECT_EQ(e->addresses[0].scope, AddressScope::Overlay);
    ASSERT_TRUE(e->wake);
    EXPECT_EQ(e->wake->relay, "home-linux-relay");
    ASSERT_EQ(e->profiles.size(), 1u);
    const auto& p = e->profiles[0];
    EXPECT_EQ(p.protocol, Protocol::Rdp);
    EXPECT_EQ(p.mode, SessionMode::Session);
    EXPECT_EQ(p.lifecycle, PersistencePolicy::MaintainWhileControllerLoggedIn);
    EXPECT_EQ(p.display.policy, DisplayPolicy::StableCanvas);
    EXPECT_EQ(p.display.width, 3840);
    EXPECT_TRUE(p.security.nlaRequired);
    EXPECT_EQ(p.security.certificate, FingerprintPolicy::Pin);
    EXPECT_EQ(p.clipboard.crossZone, PolicyRule::Prompt);
    EXPECT_EQ(p.audio.playback, AudioPlaybackPolicy::FollowFocus);
    ASSERT_EQ(e->projections.size(), 1u);
    const auto& pr = e->projections[0];
    EXPECT_EQ(pr.key, "windows-build-desktop");
    EXPECT_EQ(pr.requestedMode, DesktopProjectionMode::Independent);
    EXPECT_EQ(pr.transportProtocol, Protocol::Vnc);
    EXPECT_EQ(pr.route, ProjectionRoute::AuthenticatedCompanionTunnel);
    EXPECT_EQ(pr.endpointId, e->id);
    EXPECT_TRUE(validate(*e));

    // Everything in the Appendix A document survives export unchanged.
    const json out = endpointToJson(*e);
    EXPECT_EQ(out["schema_version"], kExportSchemaVersion);
    EXPECT_TRUE(contains(out, doc));
    // And the model round-trips exactly.
    auto again = endpointFromJson(out);
    ASSERT_TRUE(again) << again.error().message;
    EXPECT_EQ(*again, *e);
    // No secret-shaped keys are ever emitted.
    const std::string text = toJsonText(out);
    EXPECT_EQ(text.find("password"), std::string::npos);
    EXPECT_EQ(text.find("secret"), std::string::npos);
}

TEST(Serialization, TopologyAndWorkspaceRoundTrip) {
    const json tdoc = json::parse(kTopology);
    auto t = topologyFromJson(tdoc);
    ASSERT_TRUE(t) << t.error().message;
    ASSERT_EQ(t->zones.size(), 4u);
    EXPECT_EQ(t->zones[2].rect, (NormRect{0.66, 0.0, 0.34, 1.0}));
    EXPECT_EQ(t->displays[0].orientation, Orientation::Portrait);
    EXPECT_DOUBLE_EQ(t->confidenceRequired, 0.80);
    EXPECT_TRUE(validate(*t));
    EXPECT_TRUE(contains(topologyToJson(*t), tdoc));
    auto t2 = topologyFromJson(topologyToJson(*t));
    ASSERT_TRUE(t2);
    EXPECT_EQ(*t2, *t);

    const json wdoc = json::parse(kWorkspace);
    auto w = workspaceFromJson(wdoc);
    ASSERT_TRUE(w) << w.error().message;
    EXPECT_EQ(w->directSlot, 1);
    EXPECT_TRUE(w->layoutLocked);
    EXPECT_EQ(w->focusOnActivate, "main-linux");
    ASSERT_EQ(w->tiles.size(), 4u);
    EXPECT_EQ(w->tiles[2].fit, FitMode::Cover);
    EXPECT_EQ(w->tiles[2].visibilityPriority, "low");
    EXPECT_TRUE(validate(*w, *t));
    EXPECT_TRUE(contains(workspaceToJson(*w), wdoc));

    // Fully populated tile round trip.
    w->id = WorkspaceId::generate();
    w->tiles[0].id = TileId::generate();
    w->tiles[0].geometry = NormRect{0.1, 0.1, 0.5, 0.5};
    w->tiles[0].projection = ProjectionId::generate();
    w->tiles[0].pinnedAudio = true;
    w->tiles[0].labelVisible = false;
    w->tiles[0].zOrder = 3;
    auto w2 = workspaceFromJson(workspaceToJson(*w));
    ASSERT_TRUE(w2) << w2.error().message;
    EXPECT_EQ(*w2, *w);
}

TEST(Serialization, RejectsHostileOrWrongInput) {
    auto mutate = [](const char* base, auto fn) {
        json j = json::parse(base);
        fn(j);
        return j;
    };
    EXPECT_FALSE(endpointFromJson(json::array()));
    EXPECT_FALSE(endpointFromJson(json::parse(R"({"endpoint":{}})")));  // no schema_version
    auto newer = endpointFromJson(mutate(kEndpoint, [](json& j) { j["schema_version"] = 99; }));
    ASSERT_FALSE(newer);
    EXPECT_EQ(newer.error().code, ErrorCode::Unsupported);
    EXPECT_FALSE(endpointFromJson(mutate(kEndpoint, [](json& j) { j["schema_version"] = 0; })));
    EXPECT_FALSE(endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"]["id"] = "not-a-uuid"; })));
    EXPECT_FALSE(endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"].erase("name"); })));
    EXPECT_FALSE(endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"]["direct_slot"] = 10; })));
    EXPECT_FALSE(endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"]["os_family"] = "beos"; })));
    EXPECT_FALSE(endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"]["profiles"][0]["mode"] = 7; })));
    EXPECT_FALSE(endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"]["profiles"] = "x"; })));
    EXPECT_FALSE(endpointFromJson(mutate(
        kEndpoint, [](json& j) { j["endpoint"]["profiles"][0]["display"]["width"] = 18446744073709551615ull; })));
    EXPECT_FALSE(
        endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"]["name"] = std::string(100000, 'a'); })));
    auto err = endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"]["addresses"][1]["scope"] = "moon"; }));
    ASSERT_FALSE(err);
    EXPECT_EQ(err.error().message, "endpoint.addresses[1].scope has an unknown value");

    EXPECT_FALSE(topologyFromJson(mutate(kTopology, [](json& j) { j["topology"]["zones"][0]["rect"] = {0, 0, 1}; })));
    EXPECT_FALSE(topologyFromJson(mutate(kTopology, [](json& j) { j["topology"]["zones"][0]["rect"][0] = "a"; })));
    EXPECT_FALSE(workspaceFromJson(json::parse(kTopology)));  // wrong root
    EXPECT_FALSE(parseJsonText("{"));
    // Profile left in setup: imports, but validation flags the Unknown mode.
    auto setup = endpointFromJson(mutate(kEndpoint, [](json& j) { j["endpoint"]["profiles"][0].erase("mode"); }));
    ASSERT_TRUE(setup);
    EXPECT_EQ(setup->profiles[0].mode, SessionMode::Unknown);
    EXPECT_FALSE(validate(*setup));
}
