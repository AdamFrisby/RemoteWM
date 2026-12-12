// remotewm CLI tests against an in-process fake core built on remotewm::ipc::Server.
#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTimer>
#include <atomic>
#include <functional>
#include <sstream>
#include <thread>

#include "cli.h"
#include "core_api.pb.h"
#include "remotewm/base/ids.h"
#include "remotewm/ipc/server.h"

using namespace remotewm;
using namespace remotewm::cli;

namespace {

std::string uuidBytes(const char* text) {
    return Uuid::parse(text)->toBytes();
}
const char* kMac = "11111111-aaaa-4000-8000-000000000001";
const char* kWin = "22222222-bbbb-4000-8000-000000000002";
const char* kWinBook = "2222ffff-cccc-4000-8000-000000000003";

struct FakeCore : QObject {
    ipc::Server server;
    std::vector<v1::Endpoint> endpoints;
    std::vector<v1::ClientToCore> requests;  // everything received, in order
    std::set<ipc::Connection*> subscribers;
    bool connectCompletes = true;
    bool authRequired = false;
    std::string storedSecret;
    std::string enrolCode;
    std::string clientName = "laptop", clientColor = "#0072b2";
    int statsRequests = 0;

    explicit FakeCore(const QString& path) {
        auto add = [&](const char* id, const char* name, const char* alias, unsigned slot, v1::Protocol proto) {
            v1::Endpoint e;
            e.set_id(uuidBytes(id));
            e.set_display_name(name);
            e.set_alias(alias);
            e.set_slot(slot);
            e.add_addresses(std::string(alias) + ".lan");
            auto* p = e.add_profiles();
            p->set_id(Uuid::generate().toBytes());
            p->set_protocol(proto);
            p->set_host(std::string(alias) + ".lan");
            p->set_username("adam");
            p->set_is_default(true);
            e.mutable_status()->set_reachability(v1::REACHABILITY_OFFLINE);
            endpoints.push_back(e);
        };
        add(kMac, "Mac Mini", "mac-mini", 1, v1::PROTOCOL_VNC);
        add(kWin, "Windows Box", "winbox", 2, v1::PROTOCOL_RDP);
        add(kWinBook, "Windows Book", "winbook", 0, v1::PROTOCOL_RDP);
        EXPECT_TRUE(server.listen(path));
        connect(&server, &ipc::Server::newConnection, this, [this](ipc::Connection* c) {
            connect(c, &ipc::Connection::disconnected, this, [this, c] { subscribers.erase(c); });
            c->onMessage<v1::ClientToCore>(this, [this, c](const v1::ClientToCore& m) { handle(c, m); });
        });
    }

    void sendSession(ipc::Connection* c, const std::string& endpointId, v1::SessionState state) {
        v1::CoreToClient ev;
        auto* s = ev.mutable_event()->mutable_session_changed()->mutable_session();
        s->set_id(uuidBytes("99999999-0000-4000-8000-000000000009"));
        s->set_endpoint_id(endpointId);
        s->set_state(state);
        c->send(ev);
    }

    void handle(ipc::Connection* c, const v1::ClientToCore& m) {
        requests.push_back(m);
        v1::CoreToClient out;
        auto* r = out.mutable_response();
        r->set_request_id(m.request_id());
        auto error = [&](v1::ErrorCode code, const char* text) {
            r->mutable_error()->set_code(code);
            r->mutable_error()->set_message(text);
        };
        std::function<void()> after;
        if (m.has_hello()) {
            r->mutable_hello()->set_schema_version(v1::SCHEMA_VERSION_CURRENT);
            r->mutable_hello()->set_core_version("fake-1");
        } else if (m.has_get_diagnostics()) {
            auto* metrics = r->mutable_get_diagnostics()->add_session_metrics()->mutable_metrics();
            metrics->set_video_codec("tiles-zstd");
            metrics->set_frames_published(42);
            metrics->set_capture_to_encode_us(450);
        } else if (m.has_get_status()) {
            r->mutable_get_status()->set_core_version("fake-1");
            r->mutable_get_status()->set_endpoint_count(static_cast<unsigned>(endpoints.size()));
            r->mutable_get_status()->set_shield_active(true);
        } else if (m.has_list_endpoints()) {
            for (const auto& e : endpoints)
                *r->mutable_list_endpoints()->add_endpoints() = e;
        } else if (m.has_list_credentials()) {
            r->mutable_list_credentials();
        } else if (m.has_upsert_endpoint()) {
            auto e = m.upsert_endpoint().endpoint();
            if (e.id().empty())
                e.set_id(Uuid::generate().toBytes());
            *r->mutable_upsert_endpoint()->mutable_endpoint() = e;
        } else if (m.has_set_credential()) {
            if (!m.set_credential().secret().sensitive()) {
                error(v1::ERROR_CODE_INVALID_ARGUMENT, "secret not marked sensitive");
            } else {
                storedSecret = m.set_credential().secret().secret();
                auto info = m.set_credential().credential();
                info.set_id(uuidBytes("77777777-0000-4000-8000-000000000007"));
                info.set_has_secret(true);
                *r->mutable_set_credential()->mutable_credential() = info;
            }
        } else if (m.has_subscribe()) {
            subscribers.insert(c);
            r->mutable_ok();
            after = [this, c] {
                v1::CoreToClient ev;
                auto* snap = ev.mutable_event()->mutable_snapshot();
                for (const auto& e : endpoints)
                    *snap->add_endpoints() = e;
                c->send(ev);
            };
        } else if (m.has_list_relays()) {
            auto* rel = r->mutable_list_relays()->add_relays();
            rel->set_id(uuidBytes("99999999-0000-4000-8000-000000000009"));
            rel->set_name("lan");
            rel->set_address("relay.lan:47810");
            rel->set_fingerprint_sha256(std::string(64, 'f'));
            rel->add_scopes("health");
            rel->add_scopes("relay.wake");
        } else if (m.has_relay_enrol()) {
            if (!m.relay_enrol().code().sensitive()) {
                error(v1::ERROR_CODE_INVALID_ARGUMENT, "code not marked sensitive");
            } else {
                enrolCode = m.relay_enrol().code().secret();
                auto* rel = r->mutable_relay_enrol()->mutable_relay();
                rel->set_name(m.relay_enrol().name());
                rel->set_address(m.relay_enrol().address());
                rel->set_fingerprint_sha256(std::string(64, 'e'));
                rel->add_scopes("relay.wake");
            }
        } else if (m.has_delete_relay()) {
            if (m.delete_relay().name() != "lan")
                error(v1::ERROR_CODE_NOT_FOUND, "no such relay");
            else
                r->mutable_ok();
        } else if (m.has_list_virtual_desktops()) {
            error(v1::ERROR_CODE_UNSUPPORTED, "virtual desktops need a companion");
        } else if (m.has_invoke_command()) {
            const auto& inv = m.invoke_command();
            if (inv.command_id() == "nope.cmd") {
                r->mutable_invoke_command()->set_accepted(false);
            } else if (inv.command_id() == "session.special_key.send") {
                error(v1::ERROR_CODE_UNSUPPORTED, "not supported by this endpoint");
            } else if (inv.command_id() == "session.disconnect") {
                error(v1::ERROR_CODE_PERMISSION_DENIED, "controller is locked");
            } else {
                r->mutable_invoke_command()->set_accepted(true);
                if (inv.command_id() == "session.connect" && subscribers.count(c)) {
                    const std::string ep = Uuid::parse(inv.args().at("endpoint"))->toBytes();
                    after = [this, c, ep] {
                        sendSession(c, ep, v1::SESSION_STATE_CONNECTING);
                        if (authRequired)
                            sendSession(c, ep, v1::SESSION_STATE_AUTH_REQUIRED);
                        else if (connectCompletes)
                            QTimer::singleShot(
                                50, c, [this, c, ep] { sendSession(c, ep, v1::SESSION_STATE_CONNECTED_FOCUSED); });
                    };
                }
            }
        } else if (m.has_get_client_identity() || m.has_set_client_identity()) {
            if (m.has_set_client_identity() && m.set_client_identity().color() == "blue") {
                error(v1::ERROR_CODE_INVALID_ARGUMENT, "client colour: expected #rrggbb or \"default\"");
            } else {
                if (m.has_set_client_identity() && !m.set_client_identity().name().empty())
                    clientName = m.set_client_identity().name();
                if (m.has_set_client_identity() && !m.set_client_identity().color().empty())
                    clientColor = m.set_client_identity().color();
                auto* ci = r->mutable_client_identity()->mutable_identity();
                ci->set_id("0a0a0a0a-1111-4222-8333-444444444444");
                ci->set_name(clientName);
                ci->set_color(clientColor);
            }
        } else if (m.has_list_sessions()) {
            auto* s = r->mutable_list_sessions()->add_sessions();
            s->set_id(uuidBytes("99999999-0000-4000-8000-000000000009"));
            s->set_endpoint_id(uuidBytes(kMac));
            s->set_state(v1::SESSION_STATE_CONNECTED_BACKGROUND);
            auto* w = s->add_windows();
            w->set_window_id(4194310);
            w->set_session_id(s->id());
            w->set_title("Mozilla Firefox");
            w->set_app_id("firefox");
            w->set_wm_class("firefox");
            w->mutable_rect()->set_width(1280);
            w->mutable_rect()->set_height(800);
            w->set_state_flags(v1::WINDOW_STATE_FLAG_VISIBLE | v1::WINDOW_STATE_FLAG_FOCUSED);
            w->set_maximised(true);
            w->set_focus_client_id("bbbbbbbb-0000-4000-8000-000000000002");
            w->set_focus_client_name("home-desktop");
            w->set_focus_client_color("#d55e00");
            w->set_focused_by_other(true);
            auto* w2 = s->add_windows();
            w2->set_window_id(77);
            w2->set_session_id(s->id());
            w2->set_title("xterm");
            w2->set_app_id("XTerm");
            w2->mutable_rect()->set_width(484);
            w2->mutable_rect()->set_height(316);
            w2->set_state_flags(v1::WINDOW_STATE_FLAG_VISIBLE);
            w2->set_focus_client_id("0a0a0a0a-1111-4222-8333-444444444444");
            w2->set_focus_client_name("laptop");
        } else if (m.has_window_command()) {
            if (m.window_command().command().action() == v1::WINDOW_ACTION_FULLSCREEN)
                error(v1::ERROR_CODE_UNSUPPORTED, "fullscreen needs a protocol v3 seamless agent");
            else
                r->mutable_ok();
        } else if (m.has_list_apps()) {
            auto* la = r->mutable_list_apps();
            la->set_endpoint_id(m.list_apps().endpoint_id());
            auto* a = la->add_apps();
            a->set_id("firefox.desktop");
            a->set_name("Firefox");
            a->set_generic_name("Web Browser");
            a->add_categories("Network");
            a->add_categories("WebBrowser");
            la->set_total(1);
        } else if (m.has_launch_app()) {
            if (m.launch_app().app_id() == "nope.desktop")
                error(v1::ERROR_CODE_NOT_FOUND, "the endpoint has no application with that id");
            else
                r->mutable_ok();
        } else if (m.has_get_host_stats()) {
            ++statsRequests;
            auto* h = r->mutable_get_host_stats()->add_hosts();
            h->set_endpoint_id(uuidBytes(kMac));
            h->set_online(true);
            h->set_agent_protocol(3);
            h->set_windows(2);
            if (statsRequests >= 2) {  // the first answer has no sample yet
                h->set_hostname("mac-mini.lan");
                h->set_load1(0.42);
                h->set_load5(0.3);
                h->set_load15(0.25);
                h->set_cpus(16);
                h->set_cpu_percent(7.5);
                h->set_mem_total(34359738368ull);
                h->set_mem_available(17179869184ull);
                h->set_uptime_s(7200);
                h->set_sampled_unix_ms(1700000000000);
            }
            auto* old = r->mutable_get_host_stats()->add_hosts();
            old->set_endpoint_id(uuidBytes(kWin));
            old->set_agent_protocol(2);
        } else if (m.has_list_presence()) {
            auto* p = r->mutable_list_presence()->add_endpoints();
            p->set_endpoint_id(uuidBytes(kMac));
            auto* me = p->add_clients();
            me->set_id("0a0a0a0a-1111-4222-8333-444444444444");
            me->set_name("laptop");
            me->set_color("#0072b2");
            me->set_input(true);
            me->set_self(true);
            auto* them = p->add_clients();
            them->set_id("bbbbbbbb-0000-4000-8000-000000000002");
            them->set_name("home-desktop");
            them->set_color("#d55e00");
            them->set_input(true);
        } else if (m.has_list_window_placements()) {
            auto* p = r->mutable_list_window_placements()->add_placements();
            p->set_id(uuidBytes("55555555-0000-4000-8000-000000000005"));
            p->set_endpoint_id(uuidBytes(kMac));
            p->set_app_key("firefox");
            p->set_title_key("browser");
            p->set_topology("topo-desk-0123456789abcdef");
            p->set_display_id("DP-1");
            p->set_x(100);
            p->set_y(50);
            p->set_width(1280);
            p->set_height(900);
            p->set_desktop(2);
            p->set_snap("left");
            p->set_maximised(true);
        } else if (m.has_delete_window_placement()) {
            r->mutable_delete_window_placement()->set_deleted(3);
        } else {
            error(v1::ERROR_CODE_UNSUPPORTED, "not implemented in fake core");
        }
        c->send(out);
        if (after)
            after();
    }

    std::vector<v1::InvokeCommandRequest> invocations() const {
        std::vector<v1::InvokeCommandRequest> v;
        for (const auto& m : requests)
            if (m.has_invoke_command())
                v.push_back(m.invoke_command());
        return v;
    }
};

struct CliResult {
    int code = -1;
    std::string out, err;
    QJsonDocument json() const { return QJsonDocument::fromJson(QByteArray::fromStdString(out)); }
};

struct CliTest : ::testing::Test {
    QTemporaryDir tmp;
    QString sock() const { return tmp.path() + "/remotewm/core.sock"; }

    // Runs the CLI in a helper thread (it blocks on the socket) while this thread pumps
    // the fake core's event loop.
    CliResult runCli(QStringList args, const std::string& stdinText = {}, bool tty = false, bool useSocketFlag = true) {
        if (useSocketFlag)
            args = QStringList{"--socket", sock()} + args;
        CliResult res;
        std::ostringstream out, err;
        std::istringstream in(stdinText);
        std::atomic<bool> done{false};
        std::thread th([&] {
            Io io;
            io.out = &out;
            io.err = &err;
            io.in = &in;
            io.envSocket = useSocketFlag ? QString() : envSocket;
            io.stdinIsTty = [tty] { return tty; };
            io.promptSecret = [this](const std::string&) -> Result<std::string> {
                ++prompts;
                return std::string("tty-secret");
            };
            res.code = run(args, io);
            done = true;
        });
        QElapsedTimer t;
        t.start();
        while (!done && t.elapsed() < 20000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
        th.join();
        res.out = out.str();
        res.err = err.str();
        return res;
    }
    QString envSocket;
    std::atomic<int> prompts{0};
};

}  // namespace

// ---------------------------------------------------------------- parsing (no core)

TEST(Parse, ArgumentTable) {
    struct Case {
        QStringList args;
        bool ok;
        const char* group;
        const char* verb;
    };
    const std::vector<Case> cases{
        {{"status"}, true, "status", ""},
        {{"watch"}, true, "watch", ""},
        {{"endpoint", "list"}, true, "endpoint", "list"},
        {{"endpoint", "show", "mac"}, true, "endpoint", "show"},
        {{"endpoint", "show"}, false, "", ""},
        {{"endpoint", "show", "a", "b"}, false, "", ""},
        {{"endpoint", "add", "--protocol", "rdp", "--host=h"}, true, "endpoint", "add"},
        {{"endpoint", "remove", "x"}, true, "endpoint", "remove"},
        {{"endpoint", "test", "x"}, true, "endpoint", "test"},
        {{"endpoint", "wake", "x", "--wait", "--timeout", "5"}, true, "endpoint", "wake"},
        {{"endpoint", "connect", "x"}, true, "endpoint", "connect"},
        {{"endpoint", "disconnect", "x"}, true, "endpoint", "disconnect"},
        {{"endpoint", "focus", "x"}, true, "endpoint", "focus"},
        {{"endpoint", "desktops", "x"}, true, "endpoint", "desktops"},
        {{"endpoint", "frobnicate"}, false, "", ""},
        {{"projection", "list"}, true, "projection", "list"},
        {{"projection", "publish", "ep", "desk", "--name", "p1"}, true, "projection", "publish"},
        {{"projection", "publish", "p1"}, true, "projection", "publish"},
        {{"projection", "publish"}, false, "", ""},
        {{"projection", "publish", "ep", "desk", "--size", "800x600", "--view-only", "--confirm", "--wait"},
         true,
         "projection",
         "publish"},
        {{"projection", "stop", "p", "--destroy", "--confirm"}, true, "projection", "stop"},
        {{"projection", "remove", "p"}, true, "projection", "remove"},
        {{"endpoint", "companion", "ep", "comp"}, true, "endpoint", "companion"},
        {{"companion", "enrol", "host:47810", "--code-stdin", "--scopes", "health,projection"},
         true,
         "companion",
         "enrol"},
        {{"companion", "list"}, true, "companion", "list"},
        {{"companion", "remove", "comp"}, true, "companion", "remove"},
        {{"projection", "stop", "p"}, true, "projection", "stop"},
        {{"projection", "focus", "p"}, true, "projection", "focus"},
        {{"workspace", "list"}, true, "workspace", "list"},
        {{"workspace", "activate", "Dev"}, true, "workspace", "activate"},
        {{"workspace", "export", "Dev", "--output", "w.json"}, true, "workspace", "export"},
        {{"topology", "list"}, true, "topology", "list"},
        {{"clipboard", "clear"}, true, "clipboard", "clear"},
        {{"audio", "mute-all"}, true, "audio", "mute-all"},
        {{"security", "shield"}, true, "security", "shield"},
        {{"security", "unshield"}, true, "security", "unshield"},
        {{"diagnostics", "collect", "--output", "b.zip"}, true, "diagnostics", "collect"},
        {{"command", "list"}, true, "command", "list"},
        {{"relay", "enrol", "relay.lan:47810", "--code-stdin"}, true, "relay", "enrol"},
        {{"relay", "enrol"}, false, "", ""},
        {{"relay", "list"}, true, "relay", "list"},
        {{"relay", "remove", "lan"}, true, "relay", "remove"},
        {{"audio", "follow-focus"}, true, "audio", "follow-focus"},
        {{"audio", "pin"}, true, "audio", "pin"},
        {{"audio", "pin", "winbox"}, true, "audio", "pin"},
        {{"session", "end-of-day", "--mode", "disconnect-all"}, true, "session", "end-of-day"},
        {{"policy", "set", "lock_policy", "disconnect_sensitive"}, true, "policy", "set"},
        {{"policy", "set", "lock_policy"}, false, "", ""},
        {{"command", "invoke", "tile.focus.slot", "slot=2"}, true, "command", "invoke"},
        {{"command", "invoke"}, false, "", ""},
        {{"credential", "set", "mac", "--password-stdin"}, true, "credential", "set"},
        {{"status", "extra"}, false, "", ""},
        {{"bogus"}, false, "", ""},
        {{"endpoint"}, false, "", ""},
        {{"status", "--no-such-flag"}, false, "", ""},
        {{"status", "--timeout"}, false, "", ""},
        {{"status", "--json=1"}, false, "", ""},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.args.join(' ').toStdString());
        auto parsed = parseArgs(c.args);
        bool ok = parsed.has_value();
        const CommandSpec* spec = nullptr;
        if (ok) {
            auto found = findCommand(parsed->positionals);
            ok = found.has_value();
            if (ok)
                spec = *found;
        }
        EXPECT_EQ(ok, c.ok);
        if (ok && c.ok) {
            EXPECT_STREQ(spec->group, c.group);
            EXPECT_STREQ(spec->verb, c.verb);
        }
    }
}

TEST(Parse, OptionsAndFlags) {
    auto p = parseArgs({"--json", "endpoint", "add", "--host=h.example", "--port", "3390", "-o", "x", "--", "--weird"});
    ASSERT_TRUE(p);
    EXPECT_TRUE(p->has("json"));
    EXPECT_EQ(p->opt("host"), "h.example");
    EXPECT_EQ(p->opt("port"), "3390");
    EXPECT_EQ(p->opt("output"), "x");
    EXPECT_EQ(p->positionals, (QStringList{"endpoint", "add", "--weird"}));
    EXPECT_FALSE(parseArgs({"--host", "a", "--host", "b"}));
}

TEST(Parse, SecretsOnArgvRejected) {
    for (const QStringList& args : std::vector<QStringList>{{"credential", "set", "mac", "--password=hunter2"},
                                                            {"credential", "set", "mac", "--password", "hunter2"},
                                                            {"endpoint", "add", "--pass=x"},
                                                            {"credential", "set", "mac", "-phunter2"},
                                                            {"credential", "set", "mac", "--secret=x"},
                                                            {"credential", "set", "mac", "--passphrase", "x"}}) {
        auto p = parseArgs(args);
        ASSERT_FALSE(p) << args.join(' ').toStdString();
        EXPECT_NE(p.error().message.find("never accepted on the command line"), std::string::npos);
        EXPECT_EQ(p.error().message.find("hunter2"), std::string::npos);
    }
    EXPECT_TRUE(parseArgs({"credential", "set", "mac", "--password-stdin"}));
}

TEST(Resolve, AliasNameSlotPrefixAndAmbiguity) {
    const std::vector<RefCandidate> c{{uuidBytes(kMac), "mac-mini", "Mac Mini", 1},
                                      {uuidBytes(kWin), "winbox", "Windows Box", 2},
                                      {uuidBytes(kWinBook), "winbook", "Windows Book", 0},
                                      {uuidBytes("33333333-dddd-4000-8000-000000000004"), "2222", "Two", 0}};
    EXPECT_EQ(*resolveRef(c, "mac-mini", "endpoint"), 0u);
    EXPECT_EQ(*resolveRef(c, "MAC-MINI", "endpoint"), 0u);
    EXPECT_EQ(*resolveRef(c, "windows box", "endpoint"), 1u);
    EXPECT_EQ(*resolveRef(c, "2", "endpoint"), 1u);            // slot
    EXPECT_EQ(*resolveRef(c, kWinBook, "endpoint"), 2u);       // full uuid
    EXPECT_EQ(*resolveRef(c, "1111", "endpoint"), 0u);         // uuid prefix
    EXPECT_EQ(*resolveRef(c, "22222222-bb", "endpoint"), 1u);  // dashed prefix
    EXPECT_EQ(*resolveRef(c, "2222", "endpoint"), 3u);         // alias beats ambiguous prefix
    auto amb = resolveRef(c, "22222", "endpoint");             // no alias; hmm: only kWin starts 22222
    EXPECT_EQ(*amb, 1u);
    const std::vector<RefCandidate> d{c[1], c[2]};
    auto amb2 = resolveRef(d, "2222", "endpoint");
    ASSERT_FALSE(amb2);
    EXPECT_EQ(amb2.error().code, ErrorCode::InvalidArgument);
    EXPECT_NE(amb2.error().message.find("ambiguous"), std::string::npos);
    auto none = resolveRef(c, "nothing", "endpoint");
    ASSERT_FALSE(none);
    EXPECT_EQ(none.error().code, ErrorCode::NotFound);
    EXPECT_FALSE(resolveRef(c, "111", "endpoint"));  // prefix too short
}

// ---------------------------------------------------------------- against the fake core

TEST_F(CliTest, CoreNotRunningIsFriendlyAndDistinct) {
    auto r = runCli({"status"});
    EXPECT_EQ(r.code, kExitCoreNotRunning);
    EXPECT_NE(r.err.find("remotewm-core is not running"), std::string::npos);
    EXPECT_NE(r.err.find("REMOTEWM_CORE_SOCKET"), std::string::npos);
    auto j = runCli({"--json", "status"});
    EXPECT_EQ(j.code, kExitCoreNotRunning);
    EXPECT_EQ(j.json().object()["error"].toObject()["code"].toString(), "core-not-running");
}

TEST_F(CliTest, EndpointAddCarriesGatewayAndDriveSettings) {
    FakeCore core(sock());
    {
        const std::size_t before = core.requests.size();
        ASSERT_EQ(runCli({"endpoint", "add", "--protocol", "rdp", "--host", "h", "--gateway", "gw.example:8443",
                          "--gateway-username", "gwu", "--gateway-domain", "CORP", "--drive", "ro"})
                      .code,
                  kExitOk);
        const v1::ConnectionProfile* sent = nullptr;
        for (std::size_t i = before; i < core.requests.size(); ++i)
            if (core.requests[i].has_upsert_endpoint())
                sent = &core.requests[i].upsert_endpoint().endpoint().profiles(0);
        ASSERT_NE(sent, nullptr);
        EXPECT_EQ(sent->gateway_host(), "gw.example");
        EXPECT_EQ(sent->gateway_port(), 8443u);
        EXPECT_EQ(sent->gateway_username(), "gwu");
        EXPECT_EQ(sent->gateway_domain(), "CORP");
        EXPECT_EQ(sent->drive_redirection(), v1::DRIVE_REDIRECTION_MODE_READ_ONLY);
    }
}

TEST_F(CliTest, UsageErrorsNeverContactCore) {
    FakeCore core(sock());
    EXPECT_EQ(runCli({"endpoint", "show"}).code, kExitUsage);
    EXPECT_EQ(runCli({"bogus"}).code, kExitUsage);
    EXPECT_EQ(runCli({}).code, kExitUsage);
    auto pw = runCli({"credential", "set", "mac-mini", "--password=hunter2"});
    EXPECT_EQ(pw.code, kExitUsage);
    EXPECT_NE(pw.err.find("never accepted on the command line"), std::string::npos);
    EXPECT_EQ(pw.err.find("hunter2"), std::string::npos);
    EXPECT_EQ(runCli({"endpoint", "add", "--protocol", "rdp", "--host", "h", "--allow-unencrypted"}).code, kExitUsage);
    // RDP Gateway / drive redirection flags: rdp only, validated, never a secret.
    EXPECT_EQ(runCli({"endpoint", "add", "--protocol", "vnc", "--host", "h", "--gateway", "gw"}).code, kExitUsage);
    EXPECT_EQ(runCli({"endpoint", "add", "--protocol", "rdp", "--host", "h", "--drive", "maybe"}).code, kExitUsage);
    EXPECT_EQ(runCli({"endpoint", "add", "--protocol", "rdp", "--host", "h", "--gateway-username", "u"}).code,
              kExitUsage);
    EXPECT_EQ(runCli({"endpoint", "add", "--protocol", "ssh", "--host", "h"}).code, kExitUsage);
    EXPECT_EQ(runCli({"command", "invoke", "x.y", "password=abc"}).code, kExitUsage);
    EXPECT_TRUE(core.requests.empty());
    EXPECT_EQ(runCli({"--help"}).code, kExitOk);
}

TEST_F(CliTest, MetricsExposeFrameIntervalsWithoutCollectingAnArchive) {
    FakeCore core(sock());
    const auto result = runCli({"diagnostics", "metrics"});
    ASSERT_EQ(result.code, kExitOk) << result.err;
    const auto rows = result.json().array();
    ASSERT_EQ(rows.size(), 1);
    EXPECT_EQ(rows.first().toObject()["video_codec"].toString(), "tiles-zstd");
    EXPECT_EQ(rows.first().toObject()["frames_published"].toInt(), 42);
    EXPECT_EQ(rows.first().toObject()["capture_to_encode_us"].toInt(), 450);
}

TEST_F(CliTest, StatusHumanAndJson) {
    FakeCore core(sock());
    auto h = runCli({"status"});
    EXPECT_EQ(h.code, kExitOk) << h.err;
    EXPECT_NE(h.out.find("core version:        fake-1"), std::string::npos);
    auto j = runCli({"status", "--json"});
    ASSERT_EQ(j.code, kExitOk);
    const auto o = j.json().object();
    EXPECT_EQ(o["core_version"].toString(), "fake-1");
    EXPECT_EQ(o["endpoint_count"].toInt(), 3);
    EXPECT_TRUE(o["shield_active"].toBool());
    EXPECT_TRUE(o.contains("focus"));
    // First message on every connection is the CLI hello.
    ASSERT_TRUE(core.requests.front().has_hello());
    EXPECT_EQ(core.requests.front().hello().client_kind(), v1::CLIENT_KIND_CLI);
}

TEST_F(CliTest, SocketFromEnvironment) {
    FakeCore core(sock());
    envSocket = sock();
    auto r = runCli({"status"}, {}, false, false);
    EXPECT_EQ(r.code, kExitOk) << r.err;
}

TEST_F(CliTest, EndpointListJsonShapeAndTable) {
    FakeCore core(sock());
    auto j = runCli({"endpoint", "list", "--json"});
    ASSERT_EQ(j.code, kExitOk);
    const auto arr = j.json().array();
    ASSERT_EQ(arr.size(), 3);
    const auto e = arr[0].toObject();
    for (const char* key : {"id", "name", "alias", "os", "trust_zone", "slot", "colour", "addresses", "profiles",
                            "reachability", "session_ids", "last_error", "wake_on_lan", "tags"})
        EXPECT_TRUE(e.contains(key)) << key;
    EXPECT_EQ(e["id"].toString(), kMac);
    EXPECT_EQ(e["alias"].toString(), "mac-mini");
    EXPECT_EQ(e["reachability"].toString(), "offline");
    EXPECT_EQ(e["profiles"].toArray()[0].toObject()["protocol"].toString(), "vnc");
    auto h = runCli({"endpoint", "list"});
    EXPECT_NE(h.out.find("ALIAS"), std::string::npos);
    EXPECT_NE(h.out.find("winbox"), std::string::npos);
    // Listing never controls an endpoint.
    EXPECT_TRUE(core.invocations().empty());
}

TEST_F(CliTest, EndpointShowResolvesAndReportsAmbiguity) {
    FakeCore core(sock());
    auto s = runCli({"endpoint", "show", "2", "--json"});
    ASSERT_EQ(s.code, kExitOk);
    EXPECT_EQ(s.json().object()["alias"].toString(), "winbox");
    auto amb = runCli({"endpoint", "show", "2222"});
    EXPECT_EQ(amb.code, kExitAmbiguous);
    EXPECT_NE(amb.err.find("ambiguous"), std::string::npos);
    EXPECT_EQ(runCli({"endpoint", "show", "ghost"}).code, kExitNotFound);
}

TEST_F(CliTest, ConnectIsAsynchronousByDefault) {
    FakeCore core(sock());
    auto r = runCli({"endpoint", "connect", "winbox", "--json"});
    ASSERT_EQ(r.code, kExitOk) << r.err;
    EXPECT_TRUE(r.json().object()["accepted"].toBool());
    auto inv = core.invocations();
    ASSERT_EQ(inv.size(), 1u);
    EXPECT_EQ(inv[0].command_id(), "session.connect");
    EXPECT_EQ(inv[0].args().at("endpoint"), kWin);
    EXPECT_FALSE(inv[0].wait());
    for (const auto& m : core.requests)
        EXPECT_FALSE(m.has_subscribe());
}

TEST_F(CliTest, ConnectWaitFollowsStateEvents) {
    FakeCore core(sock());
    auto r = runCli({"endpoint", "connect", "winbox", "--wait", "--timeout", "5", "--json"});
    ASSERT_EQ(r.code, kExitOk) << r.err;
    EXPECT_EQ(r.json().object()["state"].toString(), "connected-focused");
    EXPECT_EQ(r.json().object()["endpoint_id"].toString(), kWin);
    bool subscribed = false;
    for (const auto& m : core.requests)
        subscribed = subscribed || m.has_subscribe();
    EXPECT_TRUE(subscribed);
}

TEST_F(CliTest, ConnectWaitTimesOut) {
    FakeCore core(sock());
    core.connectCompletes = false;
    QElapsedTimer t;
    t.start();
    auto r = runCli({"endpoint", "connect", "winbox", "--wait", "--timeout", "0.4"});
    EXPECT_EQ(r.code, kExitTimeout);
    EXPECT_NE(r.err.find("timed out"), std::string::npos);
    EXPECT_NE(r.err.find("connecting"), std::string::npos);
    EXPECT_LT(t.elapsed(), 5000);
}

TEST_F(CliTest, ConnectWaitReportsAuthRequired) {
    FakeCore core(sock());
    core.authRequired = true;
    auto r = runCli({"endpoint", "connect", "winbox", "--wait", "--timeout", "5"});
    EXPECT_EQ(r.code, kExitRejected);
    EXPECT_NE(r.err.find("authentication required"), std::string::npos);
}

TEST_F(CliTest, ExitCodesForRejectedAndUnsupported) {
    FakeCore core(sock());
    EXPECT_EQ(runCli({"command", "invoke", "nope.cmd"}).code, kExitRejected);
    EXPECT_EQ(runCli({"endpoint", "disconnect", "winbox"}).code, kExitRejected);
    auto u = runCli({"command", "invoke", "session.special_key.send", "key=super", "--json"});
    EXPECT_EQ(u.code, kExitUnsupported);
    EXPECT_EQ(u.json().object()["error"].toObject()["code"].toString(), "unsupported");
    EXPECT_EQ(runCli({"endpoint", "desktops", "mac-mini"}).code, kExitUnsupported);
    EXPECT_EQ(runCli({"topology", "list"}).code, kExitUnsupported);  // fake core has no topologies
    std::set<int> distinct{kExitUsage, kExitCoreNotRunning, kExitRejected, kExitUnsupported, kExitTimeout};
    EXPECT_EQ(distinct.size(), 5u);
    EXPECT_EQ(distinct.count(0), 0u);
}

TEST_F(CliTest, SimpleCommandsMapToRegistryIds) {
    FakeCore core(sock());
    EXPECT_EQ(runCli({"clipboard", "clear"}).code, kExitOk);
    EXPECT_EQ(runCli({"audio", "mute-all"}).code, kExitOk);
    EXPECT_EQ(runCli({"security", "shield"}).code, kExitOk);
    EXPECT_EQ(runCli({"endpoint", "focus", "winbox"}).code, kExitOk);
    EXPECT_EQ(runCli({"endpoint", "wake", "mac-mini"}).code, kExitOk);
    EXPECT_EQ(runCli({"command", "invoke", "tile.focus.direction", "direction=left"}).code, kExitOk);
    auto inv = core.invocations();
    ASSERT_EQ(inv.size(), 6u);
    EXPECT_EQ(inv[0].command_id(), "clipboard.clear");
    EXPECT_EQ(inv[1].command_id(), "audio.mute_all");
    EXPECT_EQ(inv[2].command_id(), "security.shield");
    EXPECT_EQ(inv[3].command_id(), "tile.focus.slot");
    EXPECT_EQ(inv[3].args().at("slot"), "2");
    EXPECT_EQ(inv[4].command_id(), "session.wake");
    EXPECT_EQ(inv[4].args().at("endpoint"), kMac);
    EXPECT_EQ(inv[5].args().at("direction"), "left");
    auto list = runCli({"command", "list", "--json"});
    ASSERT_EQ(list.code, kExitOk);
    EXPECT_GT(list.json().array().size(), 20);
}

TEST_F(CliTest, EndpointAddBuildsEndpoint) {
    FakeCore core(sock());
    auto r = runCli({"endpoint",
                     "add",
                     "--name",
                     "Lab VNC",
                     "--protocol",
                     "vnc",
                     "--host",
                     "lab.example",
                     "--port",
                     "5901",
                     "--username",
                     "u",
                     "--mode",
                     "current-session-share",
                     "--os",
                     "linux",
                     "--trust-zone",
                     "work",
                     "--slot",
                     "4",
                     "--mac",
                     "AA-BB-CC-DD-EE-FF",
                     "--relay",
                     "relay.lan:9000",
                     "--color",
                     "#FF8800",
                     "--allow-unencrypted",
                     "--json"});
    ASSERT_EQ(r.code, kExitOk) << r.err;
    const v1::Endpoint* sent = nullptr;
    for (const auto& m : core.requests)
        if (m.has_upsert_endpoint())
            sent = &m.upsert_endpoint().endpoint();
    ASSERT_NE(sent, nullptr);
    EXPECT_TRUE(sent->id().empty());
    EXPECT_EQ(sent->display_name(), "Lab VNC");
    EXPECT_EQ(sent->os_family(), v1::OS_FAMILY_LINUX);
    EXPECT_EQ(sent->trust_zone(), v1::TRUST_ZONE_WORK);
    EXPECT_EQ(sent->slot(), 4u);
    EXPECT_EQ(sent->colour(), "#ff8800");
    EXPECT_EQ(sent->wake_on_lan().mac_address(), "aa:bb:cc:dd:ee:ff");
    EXPECT_EQ(sent->wake_on_lan().relay_address(), "relay.lan:9000");
    ASSERT_EQ(sent->profiles_size(), 1);
    const auto& p = sent->profiles(0);
    EXPECT_EQ(p.protocol(), v1::PROTOCOL_VNC);
    EXPECT_EQ(p.host(), "lab.example");
    EXPECT_EQ(p.port(), 5901u);
    EXPECT_EQ(p.session_mode(), v1::SESSION_MODE_CURRENT_SESSION_SHARE);
    EXPECT_FALSE(p.security().require_encryption());
    EXPECT_FALSE(r.json().object()["id"].toString().isEmpty());

    core.requests.clear();
    ASSERT_EQ(runCli({"endpoint", "add", "--protocol", "vnc", "--host", "h2"}).code, kExitOk);
    for (const auto& m : core.requests)
        if (m.has_upsert_endpoint()) {
            EXPECT_TRUE(m.upsert_endpoint().endpoint().profiles(0).security().require_encryption());
            EXPECT_EQ(m.upsert_endpoint().endpoint().profiles(0).session_mode(), v1::SESSION_MODE_CONSOLE_MIRROR);
        }
}

TEST_F(CliTest, CredentialSetSecretSources) {
    FakeCore core(sock());
    // Non-TTY stdin without the explicit flag is refused before anything is read or sent.
    auto refused = runCli({"credential", "set", "winbox"}, "pipe-secret\n", false);
    EXPECT_EQ(refused.code, kExitUsage);
    EXPECT_TRUE(core.requests.empty());

    auto piped = runCli({"credential", "set", "winbox", "--password-stdin", "--json"}, "pipe-secret\n", false);
    ASSERT_EQ(piped.code, kExitOk) << piped.err;
    EXPECT_EQ(core.storedSecret, "pipe-secret");
    EXPECT_EQ(piped.out.find("pipe-secret"), std::string::npos);
    EXPECT_TRUE(piped.json().object()["linked"].toBool());
    const v1::SetCredentialRequest* set = nullptr;
    bool linked = false;
    for (const auto& m : core.requests) {
        if (m.has_set_credential())
            set = &m.set_credential();
        if (m.has_upsert_endpoint())
            linked = !m.upsert_endpoint().endpoint().profiles(0).credential_id().empty();
    }
    ASSERT_NE(set, nullptr);
    EXPECT_TRUE(set->secret().sensitive());
    EXPECT_EQ(set->credential().username(), "adam");
    EXPECT_EQ(set->credential().kind(), v1::CREDENTIAL_KIND_PASSWORD);
    EXPECT_EQ(set->credential().allowed_endpoint_ids(0), uuidBytes(kWin));
    EXPECT_TRUE(linked);

    auto prompted = runCli({"credential", "set", "mac-mini"}, "", true);
    ASSERT_EQ(prompted.code, kExitOk) << prompted.err;
    EXPECT_EQ(prompts.load(), 1);
    EXPECT_EQ(core.storedSecret, "tty-secret");
    EXPECT_EQ(runCli({"credential", "set", "winbox", "--password-stdin"}, "\n").code, kExitUsage);  // empty
}

TEST_F(CliTest, RelayEnrolListRemoveAndEndpointRelayByName) {
    FakeCore core(sock());
    // The enrolment code never comes from argv: stdin only (or a tty prompt).
    EXPECT_EQ(runCli({"relay", "enrol", "relay.lan:47810"}, "CODE-123\n").code, kExitUsage);
    EXPECT_EQ(runCli({"relay", "enrol", "relay.lan:47810", "--code", "CODE-123"}).code, kExitUsage);
    EXPECT_EQ(runCli({"relay", "enrol", "relay.lan:47810", "--code-stdin"}, "\n").code, kExitUsage);
    auto r = runCli({"relay", "enrol", "relay.lan:47810", "--code-stdin", "--name", "lan"}, "CODE-123\n");
    ASSERT_EQ(r.code, kExitOk) << r.err;
    EXPECT_EQ(core.enrolCode, "CODE-123");
    EXPECT_NE(r.out.find("Enrolled relay lan"), std::string::npos);
    EXPECT_EQ(r.out.find("CODE-123"), std::string::npos) << "the code is never echoed";
    const v1::RelayEnrolRequest* sent = nullptr;
    for (const auto& m : core.requests)
        if (m.has_relay_enrol())
            sent = &m.relay_enrol();
    ASSERT_NE(sent, nullptr);
    EXPECT_EQ(sent->name(), "lan");
    EXPECT_EQ(sent->address(), "relay.lan:47810");
    EXPECT_TRUE(sent->code().sensitive());
    // Default name: the host part of the address.
    ASSERT_EQ(runCli({"relay", "enrol", "10.0.0.7:5000", "--code-stdin"}, "X-1\n").code, kExitOk);
    EXPECT_EQ(core.requests.back().relay_enrol().name(), "10.0.0.7");

    auto list = runCli({"--json", "relay", "list"});
    ASSERT_EQ(list.code, kExitOk) << list.err;
    EXPECT_EQ(list.json().object()["relays"].toArray().at(0).toObject()["name"].toString(), "lan");
    EXPECT_NE(runCli({"relay", "list"}).out.find("relay.wake"), std::string::npos);
    EXPECT_EQ(runCli({"relay", "remove", "lan"}).code, kExitOk);
    EXPECT_EQ(runCli({"relay", "remove", "nope"}).code, kExitNotFound);

    // `endpoint add --relay <name>` stores the enrolled relay's id; an unknown name is refused.
    ASSERT_EQ(runCli({"endpoint", "add", "--protocol", "rdp", "--host", "box.lan", "--mac", "aa:bb:cc:dd:ee:ff",
                      "--relay", "lan"})
                  .code,
              kExitOk);
    const v1::Endpoint* ep = nullptr;
    for (const auto& m : core.requests)
        if (m.has_upsert_endpoint())
            ep = &m.upsert_endpoint().endpoint();
    ASSERT_NE(ep, nullptr);
    EXPECT_EQ(ep->wake_on_lan().relay_id(), uuidBytes("99999999-0000-4000-8000-000000000009"));
    EXPECT_TRUE(ep->wake_on_lan().relay_address().empty());
    EXPECT_EQ(runCli({"endpoint", "add", "--protocol", "rdp", "--host", "box.lan", "--mac", "aa:bb:cc:dd:ee:ff",
                      "--relay", "ghost"})
                  .code,
              kExitNotFound);
}

TEST_F(CliTest, AudioPolicyAndEndOfDayCommands) {
    FakeCore core(sock());
    EXPECT_EQ(runCli({"audio", "follow-focus"}).code, kExitOk);
    EXPECT_EQ(runCli({"audio", "pin", "winbox"}).code, kExitOk);
    EXPECT_EQ(runCli({"audio", "pin"}).code, kExitOk);
    EXPECT_EQ(runCli({"session", "end-of-day", "--mode", "disconnect-sensitive"}).code, kExitOk);
    EXPECT_EQ(runCli({"policy", "set", "lock_policy", "disconnect_all"}).code, kExitOk);
    auto inv = core.invocations();
    ASSERT_EQ(inv.size(), 5u);
    EXPECT_EQ(inv[0].command_id(), "audio.follow_focus");
    EXPECT_EQ(inv[1].command_id(), "audio.pin.toggle");
    EXPECT_EQ(inv[1].args().at("endpoint"), kWin);
    EXPECT_EQ(inv[2].command_id(), "audio.pin.toggle");
    EXPECT_EQ(inv[2].args().count("endpoint"), 0u);
    EXPECT_EQ(inv[3].command_id(), "session.end_of_day");
    EXPECT_EQ(inv[3].args().at("mode"), "disconnect_sensitive");
    EXPECT_EQ(inv[4].command_id(), "policy.set");
    EXPECT_EQ(inv[4].args().at("key"), "lock_policy");
    EXPECT_EQ(inv[4].args().at("value"), "disconnect_all");
}

// ---------------------------------------------------------------- desktop mode (ADR 0010)

TEST(Parse, DesktopModeCommands) {
    struct Case {
        QStringList args;
        bool ok;
    };
    const std::vector<Case> cases{
        {{"client", "show"}, true},
        {{"client", "set-name", "laptop"}, true},
        {{"client", "set-name"}, false},
        {{"client", "set-color", "#112233"}, true},
        {{"window", "list"}, true},
        {{"window", "list", "mac"}, true},
        {{"window", "maximise", "mac", "12"}, true},
        {{"window", "maximise", "mac"}, false},
        {{"window", "restore", "mac", "12"}, true},
        {{"window", "resize", "mac", "12", "800x600"}, true},
        {{"window", "resize", "mac", "12"}, false},
        {{"window", "move", "mac", "12"}, false},
        {{"app", "list", "mac"}, true},
        {{"app", "list"}, false},
        {{"app", "launch", "mac", "firefox.desktop"}, true},
        {{"app", "launch", "mac"}, false},
        {{"host", "stats"}, true},
        {{"presence"}, true},
        {{"presence", "mac"}, true},
        {{"presence", "mac", "extra"}, false},
        {{"placement", "list"}, true},
        {{"placement", "clear"}, true},
        {{"placement", "frob"}, false},
    };
    for (const auto& c : cases) {
        auto parsed = parseArgs(c.args);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(findCommand(parsed->positionals).has_value(), c.ok) << c.args.join(' ').toStdString();
    }
    auto opts = parseArgs({"placement", "list", "--endpoint", "mac", "--topology=abc"});
    ASSERT_TRUE(opts.has_value());
    EXPECT_EQ(opts->opt("endpoint"), "mac");
    EXPECT_EQ(opts->opt("topology"), "abc");
}

TEST_F(CliTest, ClientIdentityShowAndSet) {
    FakeCore core(sock());
    auto show = runCli({"client", "show", "--json"});
    ASSERT_EQ(show.code, kExitOk) << show.err;
    EXPECT_EQ(show.json().object()["name"].toString(), "laptop");
    EXPECT_EQ(show.json().object()["color"].toString(), "#0072b2");
    EXPECT_EQ(show.json().object()["id"].toString(), "0a0a0a0a-1111-4222-8333-444444444444");
    auto name = runCli({"client", "set-name", "work laptop"});
    EXPECT_EQ(name.code, kExitOk) << name.err;
    EXPECT_NE(name.out.find("work laptop"), std::string::npos);
    ASSERT_TRUE(core.requests.back().has_set_client_identity());
    EXPECT_EQ(core.requests.back().set_client_identity().name(), "work laptop");
    EXPECT_EQ(core.requests.back().set_client_identity().color(), "");
    auto color = runCli({"client", "set-color", "#D55E00"});
    EXPECT_EQ(color.code, kExitOk) << color.err;
    EXPECT_EQ(core.requests.back().set_client_identity().color(), "#D55E00");
    EXPECT_EQ(core.requests.back().set_client_identity().name(), "");
    auto bad = runCli({"client", "set-color", "blue"});
    EXPECT_EQ(bad.code, kExitRejected);
    EXPECT_NE(bad.err.find("#rrggbb"), std::string::npos) << bad.err;
}

TEST_F(CliTest, WindowListShowsHostAppSizeAndFocusOwner) {
    FakeCore core(sock());
    auto h = runCli({"window", "list"});
    ASSERT_EQ(h.code, kExitOk) << h.err;
    for (const char* needle : {"HOST", "APP", "SIZE", "FOCUS OWNER", "mac-mini", "firefox", "1280x800", "max,focused",
                               "home-desktop", "4194310", "484x316", "laptop (this client)"})
        EXPECT_NE(h.out.find(needle), std::string::npos) << needle << "\n" << h.out;
    EXPECT_EQ(h.out.find("home-desktop (this client)"), std::string::npos);
    auto j = runCli({"window", "list", "mac-mini", "--json"});
    ASSERT_EQ(j.code, kExitOk) << j.err;
    const auto arr = j.json().array();
    ASSERT_EQ(arr.size(), 2);
    const auto w = arr[0].toObject();
    EXPECT_EQ(w["host"].toString(), "Mac Mini");
    EXPECT_EQ(w["endpoint_id"].toString(), kMac);
    EXPECT_EQ(w["window_id"].toDouble(), 4194310.0);
    EXPECT_EQ(w["app"].toString(), "firefox");
    EXPECT_EQ(w["width"].toInt(), 1280);
    EXPECT_EQ(w["height"].toInt(), 800);
    EXPECT_TRUE(w["maximised"].toBool());
    EXPECT_TRUE(w["focused"].toBool());
    EXPECT_EQ(w["focus_client_name"].toString(), "home-desktop");
    EXPECT_EQ(w["focus_client_color"].toString(), "#d55e00");
    EXPECT_TRUE(w["focused_by_other"].toBool());
    EXPECT_FALSE(arr[1].toObject()["focused_by_other"].toBool());
    // Another endpoint: nothing there.
    auto none = runCli({"window", "list", "winbox", "--json"});
    ASSERT_EQ(none.code, kExitOk);
    EXPECT_EQ(none.json().array().size(), 0);
    EXPECT_TRUE(core.invocations().empty());
}

TEST_F(CliTest, WindowMaximiseRestoreResizeSendSizeOnlyCommands) {
    FakeCore core(sock());
    auto lastCommand = [&] {
        for (auto it = core.requests.rbegin(); it != core.requests.rend(); ++it)
            if (it->has_window_command())
                return it->window_command().command();
        return v1::WindowCommand();
    };
    auto max = runCli({"window", "maximise", "mac-mini", "4194310", "--size", "2560x1380"});
    ASSERT_EQ(max.code, kExitOk) << max.err;
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_MAXIMIZE);
    EXPECT_EQ(lastCommand().window_id(), 4194310u);
    EXPECT_EQ(lastCommand().session_id(), uuidBytes("99999999-0000-4000-8000-000000000009"));
    EXPECT_EQ(lastCommand().rect().width(), 2560u);
    EXPECT_EQ(lastCommand().rect().height(), 1380u);
    ASSERT_EQ(runCli({"window", "maximise", "mac-mini", "77"}).code, kExitOk);
    EXPECT_EQ(lastCommand().rect().width(), 0u) << "no work area given: as large as the endpoint allows";
    ASSERT_EQ(runCli({"window", "restore", "mac-mini", "0x4d"}).code, kExitOk);  // 0x4d = 77
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_RESTORE);
    EXPECT_EQ(lastCommand().window_id(), 77u);
    auto resize = runCli({"window", "resize", "mac-mini", "77", "800x600", "--json"});
    ASSERT_EQ(resize.code, kExitOk) << resize.err;
    EXPECT_EQ(lastCommand().action(), v1::WINDOW_ACTION_RESIZE);
    EXPECT_EQ(lastCommand().rect().width(), 800u);
    EXPECT_EQ(lastCommand().rect().height(), 600u);
    EXPECT_EQ(lastCommand().rect().x(), 0);
    EXPECT_EQ(resize.json().object()["action"].toString(), "resize");

    const auto sent = core.requests.size();
    EXPECT_EQ(runCli({"window", "resize", "mac-mini", "77", "800"}).code, kExitUsage);
    EXPECT_EQ(runCli({"window", "resize", "mac-mini", "77", "0x600"}).code, kExitUsage);
    EXPECT_EQ(runCli({"window", "restore", "mac-mini", "77", "--size", "1x1"}).code, kExitUsage);
    EXPECT_EQ(runCli({"window", "maximise", "mac-mini", "abc"}).code, kExitUsage);
    auto missing = runCli({"window", "maximise", "mac-mini", "5"});
    EXPECT_EQ(missing.code, kExitNotFound);
    EXPECT_NE(missing.err.find("no window 5"), std::string::npos) << missing.err;
    EXPECT_EQ(runCli({"window", "maximise", "winbox", "77"}).code, kExitNotFound) << "a window of another endpoint";
    for (std::size_t i = sent; i < core.requests.size(); ++i)
        EXPECT_FALSE(core.requests[i].has_window_command());
    auto unsupported = runCli({"window", "fullscreen", "mac-mini", "77"});
    EXPECT_EQ(unsupported.code, kExitUnsupported);
    EXPECT_NE(unsupported.err.find("protocol v3"), std::string::npos) << unsupported.err;
}

TEST_F(CliTest, AppListAndLaunchByIdOnly) {
    FakeCore core(sock());
    auto list = runCli({"app", "list", "mac-mini", "--refresh"});
    ASSERT_EQ(list.code, kExitOk) << list.err;
    for (const char* needle : {"firefox.desktop", "Firefox", "Web Browser", "Network,WebBrowser"})
        EXPECT_NE(list.out.find(needle), std::string::npos) << needle;
    ASSERT_TRUE(core.requests.back().has_list_apps());
    EXPECT_TRUE(core.requests.back().list_apps().refresh());
    EXPECT_TRUE(core.requests.back().list_apps().without_icons());
    EXPECT_EQ(core.requests.back().list_apps().endpoint_id(), uuidBytes(kMac));
    auto j = runCli({"app", "list", "mac-mini", "--json"});
    ASSERT_EQ(j.code, kExitOk);
    EXPECT_FALSE(core.requests.back().list_apps().refresh());
    EXPECT_EQ(j.json().array()[0].toObject()["id"].toString(), "firefox.desktop");
    EXPECT_EQ(j.json().array()[0].toObject()["categories"].toArray().size(), 2);

    auto launch = runCli({"app", "launch", "winbox", "firefox.desktop"});
    ASSERT_EQ(launch.code, kExitOk) << launch.err;
    ASSERT_TRUE(core.requests.back().has_launch_app());
    EXPECT_EQ(core.requests.back().launch_app().endpoint_id(), uuidBytes(kWin));
    EXPECT_EQ(core.requests.back().launch_app().app_id(), "firefox.desktop");
    EXPECT_NE(launch.out.find("Launched firefox.desktop on Windows Box"), std::string::npos) << launch.out;
    auto nope = runCli({"app", "launch", "winbox", "nope.desktop"});
    EXPECT_EQ(nope.code, kExitNotFound);
    EXPECT_NE(nope.err.find("no application with that id"), std::string::npos) << nope.err;
    EXPECT_EQ(runCli({"app", "launch", "ghost", "firefox.desktop"}).code, kExitNotFound);
}

TEST_F(CliTest, HostStatsWaitsForASampleAndPresenceListsClients) {
    FakeCore core(sock());
    auto stats = runCli({"host", "stats"});
    ASSERT_EQ(stats.code, kExitOk) << stats.err;
    EXPECT_GE(core.statsRequests, 2) << "polls until the agent delivered a sample";
    for (const char* needle : {"HOST", "LOAD", "mac-mini", "mac-mini.lan", "0.42 0.30 0.25", "16", "7.5%",
                               "16.0G/32.0G", "2h", "winbox", "(agent v2: no stats)"})
        EXPECT_NE(stats.out.find(needle), std::string::npos) << needle << "\n" << stats.out;
    auto j = runCli({"host", "stats", "--json"});
    ASSERT_EQ(j.code, kExitOk);
    const auto host = j.json().array()[0].toObject();
    EXPECT_EQ(host["host"].toString(), "Mac Mini");
    EXPECT_TRUE(host["online"].toBool());
    EXPECT_TRUE(host["sampled"].toBool());
    EXPECT_EQ(host["cpus"].toInt(), 16);
    EXPECT_DOUBLE_EQ(host["mem_total"].toDouble(), 34359738368.0);
    EXPECT_FALSE(j.json().array()[1].toObject()["sampled"].toBool());

    auto presence = runCli({"presence", "mac-mini"});
    ASSERT_EQ(presence.code, kExitOk) << presence.err;
    for (const char* needle : {"CLIENT", "laptop", "#0072b2", "home-desktop", "#d55e00"})
        EXPECT_NE(presence.out.find(needle), std::string::npos) << needle << "\n" << presence.out;
    ASSERT_TRUE(core.requests.back().has_list_presence());
    EXPECT_EQ(core.requests.back().list_presence().endpoint_id(), uuidBytes(kMac));
    auto all = runCli({"presence", "--json"});
    ASSERT_EQ(all.code, kExitOk);
    EXPECT_EQ(core.requests.back().list_presence().endpoint_id(), "");
    const auto clients = all.json().array()[0].toObject()["clients"].toArray();
    ASSERT_EQ(clients.size(), 2);
    EXPECT_TRUE(clients[0].toObject()["self"].toBool());
    EXPECT_FALSE(clients[1].toObject()["self"].toBool());
    EXPECT_EQ(clients[1].toObject()["name"].toString(), "home-desktop");
}

TEST_F(CliTest, PlacementListAndClear) {
    FakeCore core(sock());
    auto list = runCli({"placement", "list", "--topology", "topo-desk-0123456789abcdef"});
    ASSERT_EQ(list.code, kExitOk) << list.err;
    for (const char* needle :
         {"mac-mini", "firefox", "browser", "100,50 1280x900", "DP-1", "left,max", "topo-desk-012345"})
        EXPECT_NE(list.out.find(needle), std::string::npos) << needle << "\n" << list.out;
    ASSERT_TRUE(core.requests.back().has_list_window_placements());
    EXPECT_EQ(core.requests.back().list_window_placements().topology_fingerprint(), "topo-desk-0123456789abcdef");
    auto j = runCli({"placement", "list", "--endpoint", "mac-mini", "--json"});
    ASSERT_EQ(j.code, kExitOk);
    EXPECT_EQ(core.requests.back().list_window_placements().endpoint_id(), uuidBytes(kMac));
    const auto p = j.json().array()[0].toObject();
    EXPECT_EQ(p["app_key"].toString(), "firefox");
    EXPECT_EQ(p["width"].toInt(), 1280);
    EXPECT_EQ(p["desktop"].toInt(), 2);
    EXPECT_TRUE(p["maximised"].toBool());
    EXPECT_EQ(p["host"].toString(), "Mac Mini");

    auto clear = runCli({"placement", "clear", "--endpoint", "winbox"});
    ASSERT_EQ(clear.code, kExitOk) << clear.err;
    ASSERT_TRUE(core.requests.back().has_delete_window_placement());
    EXPECT_TRUE(core.requests.back().delete_window_placement().clear());
    EXPECT_EQ(core.requests.back().delete_window_placement().endpoint_id(), uuidBytes(kWin));
    EXPECT_EQ(core.requests.back().delete_window_placement().topology_fingerprint(), "");
    EXPECT_NE(clear.out.find("Removed 3"), std::string::npos) << clear.out;
    EXPECT_EQ(runCli({"placement", "clear", "--endpoint", "ghost"}).code, kExitNotFound);
}

TEST_F(CliTest, WatchPrintsEvents) {
    FakeCore core(sock());
    auto r = runCli({"watch", "--count", "1", "--json"});
    ASSERT_EQ(r.code, kExitOk) << r.err;
    const auto o = r.json().object();
    EXPECT_EQ(o["type"].toString(), "snapshot");
    EXPECT_EQ(o["data"].toObject()["endpoints"].toArray().size(), 3);
    auto t = runCli({"watch", "--no-snapshot", "--timeout", "0.3"});
    EXPECT_EQ(t.code, kExitOk);
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
