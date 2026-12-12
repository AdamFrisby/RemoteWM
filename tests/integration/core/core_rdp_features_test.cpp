// Routing of the worker features remotewm-rdp-worker implements (gateway, drive redirection, audio
// output state, display / monitor requests, lazy + rich clipboard), exercised with the mock
// worker so every hop through core is observable. Real-RDP verification lives in the smoke test.
#include <sys/stat.h>

#include "core_fixture.h"

using namespace remotewm_core_test;

namespace {

std::string hex(const std::string& text) {
    return QByteArray::fromStdString(text).toHex().toStdString();
}
std::string sha256(const std::string& text) {
    return QCryptographicHash::hash(QByteArray::fromStdString(text), QCryptographicHash::Sha256).toHex().toStdString();
}

class FeatureRoutingTest : public CoreTest {
protected:
    std::string credential(const std::string& name, const std::string& secret, const std::string& user = {}) {
        v1::ClientToCore req;
        auto* sc = req.mutable_set_credential();
        sc->mutable_credential()->set_name(name);
        sc->mutable_credential()->set_username(user);
        sc->mutable_credential()->set_kind(v1::CREDENTIAL_KIND_PASSWORD);
        sc->mutable_secret()->set_secret(secret);
        sc->mutable_secret()->set_sensitive(true);
        auto r = client_->request(req);
        EXPECT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
        return r.set_credential().credential().id();
    }
    void decide(const std::string& sid, bool pin) {
        auto s = client_->session(sid);
        ASSERT_TRUE(s.has_value());
        v1::ClientToCore dec;
        dec.mutable_certificate_decision()->set_session_id(sid);
        auto* d = dec.mutable_certificate_decision()->mutable_decision();
        d->set_accept(true);
        d->set_pin(pin);
        // The fingerprint under review is the one in the request event (it may be the gateway's).
        std::string fp;
        for (const auto& e : client_->events())
            if (e.has_identity_decision_requested() && e.identity_decision_requested().session_id() == sid)
                fp = e.identity_decision_requested().observed().identity().fingerprint_sha256();
        d->set_fingerprint_sha256(fp);
        auto r = client_->request(dec);
        ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
    }
    std::optional<v1::IdentityDecisionRequested> lastIdentityRequest(const std::string& sid, std::size_t from) {
        auto ev = client_->waitEvent(
            [&](const v1::StateEvent& e) {
                return e.has_identity_decision_requested() && e.identity_decision_requested().session_id() == sid;
            },
            from);
        if (!ev)
            return std::nullopt;
        return ev->identity_decision_requested();
    }
    static std::string lastLine(const std::string& path, const std::string& prefix) {
        std::string found;
        for (const auto& l : recorded(path))
            if (l.rfind(prefix, 0) == 0)
                found = l;
        return found;
    }
};

TEST_F(FeatureRoutingTest, GatewayIdentityIsReviewedAndPinnedSeparatelyAndGetsItsOwnCredential) {
    subscribe();
    const std::string gwSecret = "gateway-SECRET-5512";
    const std::string target = credential("target", kPassword, "tester");
    const std::string gw = credential("gateway", gwSecret, "gwuser");
    const std::string gwFp = std::string(64, 'a'), targetFp = std::string(64, 'b');
    const std::string rec = path("gw.rec");
    auto ep = addEndpoint("behind-gw",
                          {{"mock.gateway_fingerprint", gwFp},
                           {"mock.expect_gateway_password_sha256", sha256(gwSecret)},
                           {"mock.fingerprint", targetFp},
                           {"mock.expect_password_sha256", passwordHash()},
                           {"mock.record_file", rec}},
                          target, [&](v1::Endpoint& e) {
                              auto* p = e.mutable_profiles(0);
                              p->set_gateway_host("gw.example");
                              p->set_gateway_port(443);
                              p->set_gateway_username("gwuser");
                              p->set_gateway_domain("CORP");
                              p->set_gateway_credential_id(gw);
                          });
    std::size_t mark = client_->events().size();
    const std::string sid = connect(ep);

    // 1. The gateway's certificate is reviewed first, flagged as the gateway's.
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_IDENTITY_BLOCKED));
    auto gwReq = lastIdentityRequest(sid, mark);
    ASSERT_TRUE(gwReq.has_value());
    EXPECT_TRUE(gwReq->observed().gateway());
    EXPECT_EQ(gwReq->observed().identity().fingerprint_sha256(), gwFp);
    EXPECT_FALSE(gwReq->observed().changed_from_pinned());
    EXPECT_NE(client_->session(sid)->last_error().message().find("gateway"), std::string::npos);
    EXPECT_TRUE(client_->session(sid)->peer_identity().fingerprint_sha256().empty())
        << "the gateway is not the session's peer identity";
    EXPECT_EQ(client_->counter("gateway_credentials_delivered"), 0)
        << "no secret before the gateway identity is accepted";
    EXPECT_NE(lastLine(rec, "connect ").find("gateway=gw.example:443 gw_user=gwuser gw_pin= "), std::string::npos)
        << lastLine(rec, "connect ");
    mark = client_->events().size();
    decide(sid, true);
    if (HasFatalFailure())
        return;

    // 2. Then the target's own certificate, as a separate decision.
    auto targetReq = lastIdentityRequest(sid, mark);
    ASSERT_TRUE(targetReq.has_value());
    EXPECT_FALSE(targetReq->observed().gateway());
    EXPECT_EQ(targetReq->observed().identity().fingerprint_sha256(), targetFp);
    ASSERT_TRUE(waitFor([&] { return client_->counter("gateway_credentials_delivered") == 1; }));
    EXPECT_EQ(client_->counter("credentials_delivered"), 0) << "the target secret waits for the target identity";
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_IDENTITY_BLOCKED));
    decide(sid, true);
    if (HasFatalFailure())
        return;
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_EQ(client_->session(sid)->peer_identity().fingerprint_sha256(), targetFp);
    EXPECT_EQ(client_->counter("credentials_delivered"), 1);
    // Each credential went to its own request, with its own account.
    EXPECT_TRUE(recordedLine(rec, "kind=3 user=gwuser"));
    EXPECT_TRUE(recordedLine(rec, "kind=1 user=tester"));

    // 3. Both pins are remembered independently: a reconnect asks nothing.
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "behind-gw"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
    mark = client_->events().size();
    connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_NE(lastLine(rec, "connect ").find("gw_pin=" + gwFp), std::string::npos) << lastLine(rec, "connect ");
    EXPECT_FALSE(
        client_->waitEvent([&](const v1::StateEvent& e) { return e.has_identity_decision_requested(); }, mark, 200)
            .has_value());
    EXPECT_EQ(client_->counter("gateway_credentials_delivered"), 2);

    // 4. A changed GATEWAY certificate blocks, names the gateway, and releases no secret.
    ASSERT_EQ(client_->invoke("session.disconnect", {{"endpoint", "behind-gw"}}).error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_OFFLINE));
    {
        v1::ClientToCore get;
        get.mutable_get_endpoint()->set_id(ep.id());
        v1::Endpoint cur = client_->request(get).get_endpoint().endpoint();
        (*cur.mutable_profiles(0)->mutable_protocol_options())["mock.gateway_fingerprint"] = std::string(64, 'c');
        v1::ClientToCore up;
        *up.mutable_upsert_endpoint()->mutable_endpoint() = cur;
        ASSERT_EQ(client_->request(up).error().code(), v1::ERROR_CODE_OK);
        ep = cur;
    }
    mark = client_->events().size();
    connect(ep);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_IDENTITY_BLOCKED));
    auto changed = lastIdentityRequest(sid, mark);
    ASSERT_TRUE(changed.has_value());
    EXPECT_TRUE(changed->observed().gateway());
    EXPECT_TRUE(changed->observed().changed_from_pinned());
    EXPECT_EQ(changed->pinned_fingerprint_sha256(), gwFp);
    EXPECT_EQ(client_->session(sid)->last_error().code(), v1::ERROR_CODE_IDENTITY_MISMATCH);
    pump(300);
    EXPECT_EQ(client_->counter("gateway_credentials_delivered"), 2) << "nothing is released to a changed gateway";
    std::lock_guard lock(g_logMutex);
    EXPECT_EQ(g_logs.find(gwSecret), std::string::npos);
}

TEST_F(FeatureRoutingTest, DriveRedirectionOnlyWhenEnabledAndReadOnlyInTheRestrictedZone) {
    subscribe();
    auto plain = addEndpoint("no-drive", {{"mock.record_file", path("plain.rec")}});
    auto rw = addEndpoint("work-drive", {{"mock.record_file", path("rw.rec")}}, {}, [](v1::Endpoint& e) {
        e.mutable_profiles(0)->set_drive_redirection(v1::DRIVE_REDIRECTION_MODE_READ_WRITE);
        e.mutable_profiles(0)->set_drive_name("Transfer");
    });
    auto prod = addEndpoint("prod-drive", {{"mock.record_file", path("prod.rec")}}, {}, [](v1::Endpoint& e) {
        e.set_trust_zone(v1::TRUST_ZONE_RESTRICTED);
        e.mutable_profiles(0)->set_drive_redirection(v1::DRIVE_REDIRECTION_MODE_READ_WRITE);  // asked for rw
    });
    const std::string s1 = connect(plain), s2 = connect(rw), s3 = connect(prod);
    for (const auto& sid : {s1, s2, s3})
        ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));

    EXPECT_TRUE(recordedLine(path("plain.rec"), " drive=- "));
    EXPECT_TRUE(client_->session(s1)->drive_directory().empty());
    EXPECT_FALSE(client_->session(s1)->capabilities().drive_redirection());

    const std::string dir = data_.toStdString() + "/transfer/" + Uuid::fromBytes(rw.id())->toString();
    EXPECT_TRUE(recordedLine(path("rw.rec"), " drive=" + dir + " drive_ro=0 drive_name=Transfer"));
    EXPECT_EQ(client_->session(s2)->drive_directory(), dir);
    EXPECT_FALSE(client_->session(s2)->drive_read_only());
    EXPECT_TRUE(client_->session(s2)->capabilities().drive_redirection());
    struct stat st{};
    ASSERT_EQ(::stat(dir.c_str(), &st), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));
    EXPECT_EQ(st.st_mode & 0777, 0700u) << "the broker directory is private";

    EXPECT_TRUE(recordedLine(path("prod.rec"), " drive_ro=1 "));
    EXPECT_TRUE(client_->session(s3)->drive_read_only()) << "restricted zone: read-only whatever the profile asks";
    EXPECT_TRUE(client_->session(s3)->capabilities().drive_redirection_read_only());
    EXPECT_NE(client_->session(s3)->drive_directory(), dir) << "one directory per endpoint";
}

TEST_F(FeatureRoutingTest, AudioOutputStateFollowsThePolicyDirectives) {
    subscribe();
    auto a = addEndpoint("audio-a",
                         {{"mock.audio", "1"}, {"mock.caps_protocol", "rdp"}, {"mock.record_file", path("a.rec")}});
    auto b = addEndpoint("audio-b", {{"mock.audio", "1"}, {"mock.caps_protocol", "rdp"}});
    const std::string sa = connect(a), sb = connect(b);
    ASSERT_TRUE(client_->waitState(sa, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(client_->waitState(sb, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    // Nothing is focused: the worker was told to stay muted and says so.
    ASSERT_TRUE(waitFor([&] { return client_->session(sa)->audio().output_state() == "muted"; }))
        << client_->session(sa)->audio().output_state();
    EXPECT_TRUE(client_->session(sa)->audio().output_muted());
    EXPECT_EQ(client_->session(sa)->audio().action(), "mute");

    focus(sa);  // follow focus: the directive reaches the worker, the worker reports playing
    ASSERT_TRUE(waitFor([&] { return client_->session(sa)->audio().output_state() == "playing"; }));
    EXPECT_FALSE(client_->session(sa)->audio().output_muted());
    EXPECT_EQ(client_->session(sa)->audio().action(), "play");
    EXPECT_EQ(client_->session(sa)->audio().sample_rate(), 48000u);
    EXPECT_TRUE(recordedLine(path("a.rec"), "audio mode=1 playback=1"));
    EXPECT_EQ(client_->session(sb)->audio().output_state(), "muted");

    focus(sb);
    ASSERT_TRUE(waitFor([&] {
        return client_->session(sa)->audio().output_state() == "muted" &&
               client_->session(sb)->audio().output_state() == "playing";
    }));
    ASSERT_EQ(client_->invoke("security.shield").error().code(), v1::ERROR_CODE_OK);
    ASSERT_TRUE(waitFor([&] { return client_->session(sb)->audio().output_state() == "muted"; })) << "shield mutes";
}

TEST_F(FeatureRoutingTest, ResizeAndMonitorLayoutRequestsAndTheirResults) {
    subscribe();
    const std::string rec = path("disp.rec");
    auto ep =
        addEndpoint("displays", {{"mock.dynamic_resolution", "1"}, {"mock.record_file", rec}}, {}, [](v1::Endpoint& e) {
            auto* d = e.mutable_profiles(0)->mutable_display();
            for (int i = 0; i < 2; ++i) {
                auto* m = d->add_monitors();
                m->set_x(i * 1920);
                m->set_width(1920);
                m->set_height(1080);
                d->add_monitor_scale_percent(i == 0 ? 100 : 150);
            }
            d->set_primary_monitor_index(1);
        });
    auto fixed = addEndpoint("fixed", {});
    const std::string sid = connect(ep), fixedSid = connect(fixed);
    ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    ASSERT_TRUE(client_->waitState(fixedSid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    EXPECT_TRUE(recordedLine(rec, " monitors=2 primary=1")) << "the profile's monitor layout reaches Connect";

    // Explicit resize.
    std::size_t mark = client_->events().size();
    auto r = client_->invoke("session.resize", {{"endpoint", "displays"}, {"width", "1280"}, {"height", "720"}});
    ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
    ASSERT_TRUE(waitFor([&] { return recordedLine(rec, "resolution w=1280 h=720 automatic=0 monitors=0"); }));
    auto res = client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_display_request_result() && e.display_request_result().session_id() == sid;
        },
        mark);
    ASSERT_TRUE(res.has_value());
    EXPECT_TRUE(res->display_request_result().result().applied());
    EXPECT_EQ(res->display_request_result().result().width(), 1280u);
    auto lay = client_->waitEvent(
        [&](const v1::StateEvent& e) {
            return e.has_monitor_layout_changed() && e.monitor_layout_changed().session_id() == sid;
        },
        mark);
    ASSERT_TRUE(lay.has_value());
    EXPECT_EQ(lay->monitor_layout_changed().layout().monitors_size(), 1);
    EXPECT_EQ(client_->session(sid)->last_display_result().width(), 1280u);

    // A monitor layout from the shell.
    mark = client_->events().size();
    r = client_->invoke("session.monitors.set", {{"endpoint", "displays"},
                                                 {"monitors", "0,0,1280,720;1280,0,1024,768"},
                                                 {"primary", "1"},
                                                 {"scales", "100;150"}});
    ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
    ASSERT_TRUE(waitFor([&] { return recordedLine(rec, "automatic=0 monitors=2 primary=1 scales=100;150"); }));
    lay = client_->waitEvent([&](const v1::StateEvent& e) { return e.has_monitor_layout_changed(); }, mark);
    ASSERT_TRUE(lay.has_value());
    const auto& layout = lay->monitor_layout_changed().layout();
    ASSERT_EQ(layout.monitors_size(), 2);
    EXPECT_TRUE(layout.monitors(1).primary());
    EXPECT_EQ(layout.monitors(1).scale_percent(), 150u);
    EXPECT_EQ(layout.desktop_width(), 2304u);
    ASSERT_TRUE(waitFor([&] { return client_->session(sid)->monitor_layout().monitors_size() == 2; }));

    // Bad input and honest capability gating.
    EXPECT_EQ(
        client_->invoke("session.monitors.set", {{"endpoint", "displays"}, {"monitors", "0,0,10"}}).error().code(),
        v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(
        client_
            ->invoke("session.monitors.set", {{"endpoint", "displays"}, {"monitors", "0,0,1280,720"}, {"primary", "3"}})
            .error()
            .code(),
        v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(
        client_->invoke("session.resize", {{"endpoint", "displays"}, {"width", "5"}, {"height", "5"}}).error().code(),
        v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_EQ(
        client_->invoke("session.resize", {{"endpoint", "fixed"}, {"width", "1280"}, {"height", "720"}}).error().code(),
        v1::ERROR_CODE_UNSUPPORTED);

    // A tile that follows the remote resolution asks automatically (the worker rate-limits those).
    auto ws = addWorkspace("desk", {ep.id()},
                           [](v1::Workspace& w) { w.mutable_tiles(0)->set_fit_mode(v1::FIT_MODE_MATCH_REMOTE); });
    v1::ClientToCore geo;
    geo.mutable_report_tile_geometry()->set_tile_id(ws.tiles(0).id());
    geo.mutable_report_tile_geometry()->set_visibility(v1::VISIBILITY_TIER_VISIBLE);
    geo.mutable_report_tile_geometry()->mutable_pixel_size()->set_width(1600);
    geo.mutable_report_tile_geometry()->mutable_pixel_size()->set_height(900);
    ASSERT_EQ(client_->request(geo).error().code(), v1::ERROR_CODE_OK);
    EXPECT_TRUE(waitFor([&] { return recordedLine(rec, "resolution w=1600 h=900 automatic=1"); }));
}

TEST_F(FeatureRoutingTest, ClipboardIsFetchedLazilyAndRichFormatsStayInsideOneTrustZone) {
    subscribe();
    const std::string text = "lazy clipboard text 7731", html = "<b>rich 7731</b>";
    const std::string recA = path("a.rec"), ctlA = path("a.ctl"), recB = path("b.rec"), recC = path("c.rec"),
                      recD = path("d.rec");
    {
        std::ofstream touch(ctlA);
    }
    auto zone = [](v1::TrustZone z) {
        return [z](v1::Endpoint& e) {
            e.set_trust_zone(z);
            e.mutable_profiles(0)->mutable_clipboard_policy()->set_direction(v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL);
        };
    };
    auto a =
        addEndpoint("clip-a", {{"mock.record_file", recA}, {"mock.control_file", ctlA}}, {}, zone(v1::TRUST_ZONE_WORK));
    auto b = addEndpoint("clip-b", {{"mock.record_file", recB}}, {}, zone(v1::TRUST_ZONE_WORK));
    auto c = addEndpoint("clip-c", {{"mock.record_file", recC}}, {}, zone(v1::TRUST_ZONE_PERSONAL));
    auto d = addEndpoint("clip-d", {{"mock.record_file", recD}}, {}, zone(v1::TRUST_ZONE_RESTRICTED));
    const std::string sa = connect(a), sb = connect(b), sc = connect(c), sd = connect(d);
    for (const auto& sid : {sa, sb, sc, sd})
        ASSERT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    // Session clipboard policy comes from the trust zone: rich formats are off for the restricted zone.
    EXPECT_TRUE(recordedLine(recA, " html=1 images=1 "));
    EXPECT_TRUE(recordedLine(recD, " html=0 images=0 "));
    EXPECT_FALSE(client_->session(sd)->capabilities().clipboard().html());

    // A lazy offer (sizes unknown): announced content-free, nothing is pulled from the remote.
    control(ctlA, "clipl " + hex(text) + " " + hex(html));
    ASSERT_TRUE(waitFor([&] { return client_->counter("clipboard_offers_lazy") == 1; }));
    pump(300);
    EXPECT_FALSE(recordedLine(recA, "clipboard_requested")) << "a lazy offer must not be fetched before a paste";

    // Paste into the same zone: text is fetched now, and HTML when the target asks for it.
    focus(sb);
    auto paste = client_->invoke("clipboard.paste");
    ASSERT_EQ(paste.error().code(), v1::ERROR_CODE_OK) << paste.error().message();
    EXPECT_EQ(paste.invoke_command().result().at("status"), "fetching");
    ASSERT_TRUE(waitFor([&] { return recordedLine(recB, "clipboard_received " + hex(text)); }))
        << "text delivered after the lazy fetch";
    ASSERT_TRUE(waitFor([&] { return recordedLine(recB, "clipboard_received_html " + hex(html)); }))
        << "same zone: HTML is relayed on request";
    EXPECT_TRUE(recordedLine(recA, "clipboard_requested format=1"));
    EXPECT_TRUE(recordedLine(recA, "clipboard_requested format=2"));
    EXPECT_EQ(client_->counter("clipboard_rich_deliveries"), 1);

    // The text matrix is unchanged: Work -> Personal stays denied.
    focus(sc);
    EXPECT_EQ(client_->invoke("clipboard.paste").error().code(), v1::ERROR_CODE_PERMISSION_DENIED);
    EXPECT_TRUE(recordedLine(recC, " html=1 images=1 "));

    // Paste into another zone (Work -> restricted, with the confirmation the matrix wants): text only, never HTML.
    focus(sd);
    paste = client_->invoke("clipboard.paste");
    ASSERT_EQ(paste.error().code(), v1::ERROR_CODE_OK) << paste.error().message();
    ASSERT_EQ(paste.invoke_command().result().at("status"), "needs_confirmation");
    auto ok = client_->invoke("clipboard.confirm",
                              {{"request", paste.invoke_command().result().at("request")}, {"allow", "true"}});
    ASSERT_EQ(ok.error().code(), v1::ERROR_CODE_OK) << ok.error().message();
    ASSERT_TRUE(waitFor([&] { return recordedLine(recD, "clipboard_received " + hex(text)); }));
    pump(300);
    EXPECT_FALSE(recordedLine(recD, "clipboard_received_html")) << "rich formats do not cross trust zones";
    EXPECT_EQ(client_->counter("clipboard_rich_deliveries"), 1);

    // An HTML-only item cannot cross zones at all.
    control(ctlA, "clipl - " + hex(html));
    ASSERT_TRUE(waitFor([&] { return client_->counter("clipboard_offers_lazy") == 2; }));
    v1::ClientToCore get;
    get.mutable_clipboard_request()->set_format(v1::CLIPBOARD_FORMAT_HTML);
    EXPECT_EQ(client_->request(get).error().code(), v1::ERROR_CODE_PERMISSION_DENIED);
    ASSERT_EQ(client_->invoke("policy.set", {{"key", "controller_trust_zone"}, {"value", "work"}}).error().code(),
              v1::ERROR_CODE_OK);
    const auto copy = client_->request(get);
    ASSERT_TRUE(copy.has_clipboard_data()) << copy.error().message();
    EXPECT_EQ(copy.clipboard_data().format(), v1::CLIPBOARD_FORMAT_HTML);
    EXPECT_EQ(copy.clipboard_data().data(), html);
    get.mutable_clipboard_request()->set_max_bytes(2);
    EXPECT_EQ(client_->request(get).error().code(), v1::ERROR_CODE_UNAVAILABLE);
    auto denied = client_->invoke("clipboard.paste");  // still focused on clip-d (other zone)
    EXPECT_EQ(denied.error().code(), v1::ERROR_CODE_PERMISSION_DENIED) << denied.error().message();
    focus(sb);
    auto same = client_->invoke("clipboard.paste");
    ASSERT_EQ(same.error().code(), v1::ERROR_CODE_OK) << same.error().message();
    ASSERT_TRUE(waitFor([&] { return client_->counter("clipboard_rich_deliveries") == 2; }));

    // A controller rich offer is metadata only, bound to its source client and current target.
    v1::ClientToCore offer, item;
    offer.mutable_clipboard_offer()->set_offer_id("local-rich");
    offer.mutable_clipboard_offer()->add_formats()->set_format(v1::CLIPBOARD_FORMAT_HTML);
    ASSERT_EQ(client_->request(offer).error().code(), v1::ERROR_CODE_OK);
    auto* data = item.mutable_clipboard_data();
    data->set_format(v1::CLIPBOARD_FORMAT_HTML);
    data->set_offer_id("local-rich");
    data->set_paste_session_id(sb);
    data->set_data("<i>from controller</i>");
    focus(sc);
    EXPECT_NE(client_->request(item).error().code(), v1::ERROR_CODE_OK);
    data->set_paste_session_id(sc);
    EXPECT_EQ(client_->request(item).error().code(), v1::ERROR_CODE_PERMISSION_DENIED);
    focus(sb);
    data->set_paste_session_id(sb);
    const auto sent = client_->request(item);
    ASSERT_EQ(sent.error().code(), v1::ERROR_CODE_OK) << sent.error().message();
    EXPECT_TRUE(waitFor([&] { return recordedLine(recB, "clipboard_received_html " + hex(data->data())); }));
    std::lock_guard lock(g_logMutex);
    EXPECT_EQ(g_logs.find(text), std::string::npos) << "clipboard text in logs";
    EXPECT_EQ(g_logs.find("rich 7731"), std::string::npos) << "clipboard HTML in logs";
}

// A server that refuses this client's capabilities (KRdp 6.x against a worker whose FreeRDP cannot decode H.264:
// the worker reports FAILED / UNSUPPORTED / retryable=false) must end OFFLINE with the explanation in last_error,
// never in an endless "Reconnecting" loop -- whether it refuses the first attempt, right after connecting, or a
// reconnect attempt.
TEST_F(FeatureRoutingTest, CapabilityRefusalEndsOfflineWithTheReasonAndIsNeverRetried) {
    subscribe();
    auto connects = [](const std::string& rec) {
        int n = 0;
        for (const auto& l : recorded(rec))
            if (l.rfind("connect ", 0) == 0)
                ++n;
        return n;
    };
    auto refused = [&](const std::string& sid) {
        auto s = client_->session(sid);
        return s && s->state() == v1::SESSION_STATE_OFFLINE && s->last_error().code() == v1::ERROR_CODE_UNSUPPORTED;
    };
    auto expectExplained = [&](const std::string& sid) {
        auto s = client_->session(sid);
        ASSERT_TRUE(s.has_value());
        EXPECT_NE(s->last_error().message().find("requires H.264 (AVC420)"), std::string::npos)
            << s->last_error().message();
        EXPECT_EQ(s->reconnect_attempt(), 0u);
    };

    // 1. Refused on the very first attempt.
    const std::string gate1 = path("refuse1"), r1 = path("r1.rec");
    {
        std::ofstream(gate1) << "refuse";
    }
    auto first = addEndpoint("refuses-at-once", {{"mock.refuse_file", gate1}, {"mock.record_file", r1}});
    const std::string s1 = connect(first);
    ASSERT_TRUE(waitFor([&] { return refused(s1); })) << client_->session(s1)->DebugString();
    expectExplained(s1);

    // 2. Connected, then refused (KRdp closes the connection right after the graphics capability exchange).
    const std::string r2 = path("r2.rec");
    auto second = addEndpoint("refuses-after-connect", {{"mock.refuse_after_ms", "300"}, {"mock.record_file", r2}});
    const std::string s2 = connect(second);
    ASSERT_TRUE(waitFor([&] { return refused(s2); })) << client_->session(s2)->DebugString();
    expectExplained(s2);

    // 3. A dropped session whose reconnect attempt is refused stops there.
    const std::string gate3 = path("refuse3"), r3 = path("r3.rec"), ctl3 = path("r3.ctl");
    auto third = addEndpoint("refuses-on-reconnect",
                             {{"mock.refuse_file", gate3}, {"mock.control_file", ctl3}, {"mock.record_file", r3}});
    const std::string s3 = connect(third);
    ASSERT_TRUE(client_->waitState(s3, v1::SESSION_STATE_CONNECTED_BACKGROUND));
    {
        std::ofstream(gate3) << "refuse";
    }
    control(ctl3, "drop");
    ASSERT_TRUE(waitFor([&] { return refused(s3); }, 15000)) << client_->session(s3)->DebugString();
    EXPECT_NE(client_->session(s3)->last_error().message().find("requires H.264 (AVC420)"), std::string::npos);

    // Nothing retries on its own afterwards.
    EXPECT_FALSE(waitFor([&] { return connects(r1) > 1 || connects(r2) > 1 || connects(r3) > 2; }, 4000))
        << connects(r1) << " " << connects(r2) << " " << connects(r3);
    EXPECT_EQ(connects(r1), 1);
    EXPECT_EQ(connects(r2), 1);
    EXPECT_EQ(connects(r3), 2);
    for (const auto& sid : {s1, s2, s3})
        EXPECT_EQ(client_->session(sid)->state(), v1::SESSION_STATE_OFFLINE);
}

}  // namespace
