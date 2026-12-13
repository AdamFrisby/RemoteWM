// Protocol v3 (ADR 0010): round trips, v2 compatibility of the wire, limits and hostile input.
#include <gtest/gtest.h>

#include <random>

#include "remotewm/seamless/protocol.h"

using namespace remotewm::seamless;
using remotewm::ErrorCode;

namespace {
std::string strip(std::string s) {
    EXPECT_FALSE(s.empty());
    EXPECT_EQ(s.back(), '\n');
    s.pop_back();
    EXPECT_EQ(s.find('\n'), std::string::npos);
    return s;
}
RemoteWindow v3Window() {
    RemoteWindow w;
    w.id = 0x1400005;
    w.title = "Mozilla Firefox";
    w.appId = "firefox";
    w.rect = {10, 20, 800, 600};
    w.state.focused = true;
    w.state.modal = true;
    w.state.urgent = true;
    w.wmClass = "firefox";
    w.wmInstance = "Navigator";
    w.role = "browser";
    w.transientFor = 0x1400001;
    w.hints = SizeHints{{100, 50}, {4000, 3000}, {7, 13}, {4, 2}};
    w.iconSerial = 17;
    w.desktopFile = "firefox.desktop";
    w.focusClient = "0b9c2f0e-4c0f-4e1c-9f5e-1a2b3c4d5e6f";
    return w;
}
std::vector<std::uint8_t> bytes(std::size_t n, std::uint8_t seed = 1) {
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; ++i)
        v[i] = static_cast<std::uint8_t>(seed + i * 7);
    return v;
}
// Smallest thing pngDimensions accepts: signature + IHDR header with the given size.
std::vector<std::uint8_t> fakePng(std::uint32_t w, std::uint32_t h) {
    std::vector<std::uint8_t> p = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    for (std::uint32_t v : {w, h})
        for (int s = 24; s >= 0; s -= 8)
            p.push_back(static_cast<std::uint8_t>(v >> s));
    p.resize(64, 0);
    return p;
}
}  // namespace

TEST(ProtocolV3, WindowMetadataRoundTripsAndIsAbsentFromTheV2Wire) {
    const RemoteWindow w = v3Window();
    auto back = parseAgentMessage(strip(encode(WindowAdded{4, w})));
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(std::get<WindowAdded>(*back).window, w);

    // What a v1/v2 connection is sent: no v3 key at all, and the same bytes as before v3 existed for a window
    // without v3 data.
    const std::string v2 = encode(WindowChanged{5, w}, 2);
    for (const char* key : {"\"class\"", "\"instance\"", "\"role\"", "transient_for", "\"min\"", "\"max\"", "\"inc\"",
                            "\"base\"", "\"icon\"", "desktop_file", "focus_client", "urgent", "\"modal\":"})
        EXPECT_EQ(v2.find(key), std::string::npos) << key << " leaked into the v2 wire: " << v2;
    auto v2back = parseAgentMessage(strip(v2));
    ASSERT_TRUE(v2back);
    RemoteWindow plain = w;
    plain.wmClass.clear();
    plain.wmInstance.clear();
    plain.role.clear();
    plain.transientFor = 0;
    plain.hints = {};
    plain.iconSerial = 0;
    plain.desktopFile.clear();
    plain.focusClient.clear();
    plain.state.urgent = false;
    EXPECT_EQ(std::get<WindowChanged>(*v2back).window, plain);
    RemoteWindow bare = plain;
    bare.state.modal = false;  // "modal":true is a v3 key
    EXPECT_EQ(encode(WindowChanged{5, bare}, 3), encode(WindowChanged{5, bare}, 2))
        << "default v3 values must be omitted";

    DesktopSnapshot s;
    s.seq = 9;
    s.desktopWidth = 1920;
    s.desktopHeight = 1080;
    s.windows = {w, plain};
    s.windows[1].id = 77;
    auto snap = parseAgentMessage(strip(encode(s)));
    ASSERT_TRUE(snap) << snap.error().message;
    EXPECT_EQ(std::get<DesktopSnapshot>(*snap).windows, s.windows);
    EXPECT_EQ(encode(s, 2).find("focus_client"), std::string::npos);
}

TEST(ProtocolV3, AFullSnapshotOfV3WindowsStaysWithinTheParserBudgets) {
    DesktopSnapshot s;
    s.desktopWidth = 1920;
    s.desktopHeight = 1080;
    for (std::size_t i = 0; i < Limits{}.maxWindows; ++i) {
        RemoteWindow w = v3Window();
        w.id = 1000 + i;
        w.state.maximised = w.state.fullscreen = w.state.occluded = w.state.minimised = true;
        s.windows.push_back(w);
    }
    const std::string line = strip(encode(s));
    ASSERT_LT(line.size(), Limits{}.maxMessageBytes);
    auto back = parseAgentMessage(line);
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(std::get<DesktopSnapshot>(*back).windows.size(), Limits{}.maxWindows);
}

TEST(ProtocolV3, ControllerHelloCarriesTheClientIdentity) {
    Request r;
    r.kind = Request::Kind::Hello;
    r.req = 1;
    r.hello.version = 3;
    r.hello.frames = r.hello.input = true;
    r.hello.encodings = {PixelEncoding::Zlib};
    r.hello.client = {"laptop-01", "Adam's laptop", "#12ab9F"};
    auto back = parseRequest(strip(encode(r)));
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, r);

    // A default-constructed hello is still the v2 hello (existing callers) and carries no client.
    Request v2;
    v2.kind = Request::Kind::Hello;
    EXPECT_EQ(v2.hello.version, 2);
    EXPECT_EQ(encode(v2).find("client"), std::string::npos);
    EXPECT_EQ(HelloAck{}.version, 2);
    // "client" on a v2 hello is ignored.
    auto ignored = parseRequest(R"({"type":"hello","req":1,"version":2,"client":{"id":"x","color":"#000000"}})");
    ASSERT_TRUE(ignored);
    EXPECT_TRUE(ignored->hello.client.id.empty());

    HelloAck ack;
    ack.req = 1;
    ack.version = 3;
    ack.input = true;
    auto a = parseAgentMessage(strip(encode(ack)));
    ASSERT_TRUE(a);
    EXPECT_EQ(std::get<HelloAck>(*a).version, 3);

    const char* bad[] = {
        R"({"type":"hello","req":1,"version":3})",  // no client
        R"({"type":"hello","req":1,"version":3,"client":"me"})",
        R"({"type":"hello","req":1,"version":3,"client":{"name":"x","color":"#000000"}})",  // no id
        R"({"type":"hello","req":1,"version":3,"client":{"id":"","name":"x","color":"#000000"}})",
        R"({"type":"hello","req":1,"version":3,"client":{"id":"a b","name":"x","color":"#000000"}})",  // charset
        R"({"type":"hello","req":1,"version":3,"client":{"id":"a\"b","name":"x","color":"#000000"}})",
        R"({"type":"hello","req":1,"version":3,"client":{"id":"../x","name":"x","color":"#000000"}})",
        R"({"type":"hello","req":1,"version":3,"client":{"id":"a","name":"x"}})",  // no colour
        R"({"type":"hello","req":1,"version":3,"client":{"id":"a","name":"x","color":"red"}})",
        R"({"type":"hello","req":1,"version":3,"client":{"id":"a","name":"x","color":"#12345g"}})",
        R"({"type":"hello","req":1,"version":3,"client":{"id":"a","name":"x","color":"#1234567"}})",
        R"({"type":"hello","req":1,"version":3,"client":{"id":"a","name":7,"color":"#123456"}})",
    };
    for (const char* line : bad)
        EXPECT_FALSE(parseRequest(line)) << line;
    const std::string longId(Limits{}.maxClientIdBytes + 1, 'a'), longName(Limits{}.maxClientNameBytes + 1, 'n');
    EXPECT_FALSE(
        parseRequest(R"({"type":"hello","req":1,"version":3,"client":{"id":")" + longId + R"(","color":"#000000"}})"));
    EXPECT_FALSE(parseRequest(R"({"type":"hello","req":1,"version":3,"client":{"id":"a","name":")" + longName +
                              R"(","color":"#000000"}})"));
    // Display names are sanitised like titles (bidi override, control characters).
    auto spoof = parseRequest(
        "{\"type\":\"hello\",\"req\":1,\"version\":3,\"client\":{\"id\":\"a\",\"name\":\"ok\xE2\x80\xAE\\u0007x\","
        "\"color\":\"#000000\"}}");
    ASSERT_TRUE(spoof);
    EXPECT_EQ(spoof->hello.client.name, "ok x");
}

TEST(ProtocolV3, RequestsRoundTrip) {
    auto rt = [](const Request& r) {
        auto back = parseRequest(strip(encode(r)));
        ASSERT_TRUE(back) << encode(r) << back.error().message;
        EXPECT_EQ(*back, r) << encode(r);
    };
    Request r;
    r.req = 5;
    r.window = 123;
    for (auto k :
         {Request::Kind::Restore, Request::Kind::Fullscreen, Request::Kind::Unfullscreen, Request::Kind::GetIcon}) {
        r.kind = k;
        rt(r);
    }
    r.kind = Request::Kind::Maximise;
    rt(r);  // no work area
    r.rect = {0, 0, 2560, 1380};
    rt(r);
    r.kind = Request::Kind::Resize;
    r.rect = {0, 0, 800, 600};
    rt(r);
    Request apps;
    apps.kind = Request::Kind::ListApps;
    apps.req = 9;
    rt(apps);
    Request launch;
    launch.kind = Request::Kind::Launch;
    launch.req = 10;
    launch.app = "org.mozilla.firefox.desktop";
    rt(launch);
    launch.appearance = LaunchAppearance::Light;
    rt(launch);
    launch.appearance = LaunchAppearance::Dark;
    rt(launch);
    EXPECT_FALSE(parseRequest(R"({"type":"launch","app":"x.desktop","appearance":3})"));
    EXPECT_FALSE(parseRequest(R"({"type":"launch","app":"x.desktop","appearance":"dark"})"));
    Request stats;
    stats.kind = Request::Kind::SubscribeStats;
    stats.req = 11;
    stats.intervalMs = 2000;
    rt(stats);
    stats.intervalMs = 0;
    rt(stats);
    // Intervals are clamped, never rejected.
    EXPECT_EQ(parseRequest(R"({"type":"subscribe_stats","req":1,"interval_ms":5})")->intervalMs, kMinStatsIntervalMs);
    EXPECT_EQ(parseRequest(R"({"type":"subscribe_stats","req":1,"interval_ms":4000000000})")->intervalMs,
              kMaxStatsIntervalMs);
}

TEST(ProtocolV3, HostileRequestsAreRejected) {
    const char* bad[] = {
        R"({"type":"maximise","req":1})",  // no window
        R"({"type":"maximise","req":1,"id":0})",
        R"({"type":"maximise","req":1,"id":5,"w":100})",  // half a work area
        R"({"type":"maximise","req":1,"id":5,"w":-1,"h":5})",
        R"({"type":"maximise","req":1,"id":5,"w":40000,"h":5})",
        R"({"type":"maximise","req":1,"id":5,"w":1.5,"h":5})",
        R"({"type":"resize","req":1,"id":5})",
        R"({"type":"resize","req":1,"id":5,"w":0,"h":10})",
        R"({"type":"resize","req":1,"id":5,"w":10,"h":32768})",
        R"({"type":"resize","req":1,"id":5,"w":"10","h":10})",
        R"({"type":"get_icon","req":1})",
        R"({"type":"restore","req":1,"id":"5"})",
        R"({"type":"launch","req":1})",
        R"({"type":"launch","req":1,"app":7})",
        R"({"type":"launch","req":1,"app":""})",
        R"({"type":"launch","req":1,"app":"xterm"})",  // not an id
        R"({"type":"launch","req":1,"app":".desktop"})",
        R"({"type":"launch","req":1,"app":"../../bin/sh.desktop"})",  // path
        R"({"type":"launch","req":1,"app":"/usr/share/applications/x.desktop"})",
        R"({"type":"launch","req":1,"app":"a b.desktop"})",
        R"({"type":"launch","req":1,"app":"a\u0000b.desktop"})",
        R"({"type":"launch","req":1,"app":"a\nb.desktop"})",
        R"({"type":"launch","req":1,"app":".hidden.desktop"})",
        R"({"type":"launch","req":1,"app":"sh -c reboot;.desktop"})",
        R"({"type":"launch","req":1,"app":"xterm.desktop","cmd":"rm -rf /","app":"rm -rf /"})",  // last duplicate wins:
                                                                                                 // invalid
        R"({"type":"subscribe_stats","req":1})",
        R"({"type":"subscribe_stats","req":1,"interval_ms":-1})",
        R"({"type":"subscribe_stats","req":1,"interval_ms":"2000"})",
        R"({"type":"exec","req":1,"cmd":"xterm"})",  // there is no arbitrary-command request
        R"({"type":"launch_command","req":1,"argv":["sh"]})",
    };
    for (const char* line : bad)
        EXPECT_FALSE(parseRequest(line)) << line;
    EXPECT_FALSE(parseRequest(R"({"type":"launch","req":1,"app":")" + std::string(Limits{}.maxDesktopIdBytes, 'a') +
                              R"(.desktop"})"));
    EXPECT_TRUE(validDesktopId("org.gnome.Calculator.desktop"));
    EXPECT_FALSE(validDesktopId("org.gnome.Calculator"));
    // Extra members of a launch request are ignored, never executed: only "app" is read.
    auto l = parseRequest(R"({"type":"launch","req":1,"app":"xterm.desktop","args":["-e","sh"],"exec":"sh"})");
    ASSERT_TRUE(l);
    EXPECT_EQ(l->app, "xterm.desktop");
}

TEST(ProtocolV3, PresenceAndFocusOwnerRoundTripAndLimits) {
    Presence p;
    p.clients = {{"laptop", "Laptop", "#ff0000", true, true}, {"desk.top_2", "Home desktop", "#00ff7f", false, false}};
    auto back = parseAgentMessage(strip(encode(p)));
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(std::get<Presence>(*back).clients, p.clients);
    EXPECT_TRUE(std::get<Presence>(*parseAgentMessage(R"({"type":"presence","clients":[]})")).clients.empty());

    auto f = parseAgentMessage(strip(encode(FocusOwner{123, "laptop"})));
    ASSERT_TRUE(f);
    EXPECT_EQ(std::get<FocusOwner>(*f), (FocusOwner{123, "laptop"}));
    auto none = parseAgentMessage(strip(encode(FocusOwner{0, ""})));
    ASSERT_TRUE(none);
    EXPECT_EQ(std::get<FocusOwner>(*none), (FocusOwner{}));
    // The encoder never emits an id the parser would refuse.
    EXPECT_EQ(std::get<FocusOwner>(*parseAgentMessage(strip(encode(FocusOwner{1, "not valid!"})))).client, "");

    std::string many = R"({"type":"presence","clients":[)";
    for (std::size_t i = 0; i <= Limits{}.maxClients; ++i)
        many += std::string(i ? "," : "") + R"({"id":"c)" + std::to_string(i) + R"("})";
    many += "]}";
    auto tooMany = parseAgentMessage(many);
    ASSERT_FALSE(tooMany);
    EXPECT_EQ(tooMany.error().code, ErrorCode::ResourceExhausted);
    const char* bad[] = {
        R"({"type":"presence"})",
        R"({"type":"presence","clients":{}})",
        R"({"type":"presence","clients":["laptop"]})",
        R"({"type":"presence","clients":[{"name":"x"}]})",
        R"({"type":"presence","clients":[{"id":"a b"}]})",
        R"({"type":"presence","clients":[{"id":"a","color":"#12"}]})",
        R"({"type":"presence","clients":[{"id":"a","input":"yes"}]})",
        R"({"type":"presence","clients":[{"id":"a","self":1}]})",
        R"({"type":"focus_owner"})",
        R"({"type":"focus_owner","id":-1,"client":""})",
        R"({"type":"focus_owner","id":1,"client":7})",
        R"({"type":"focus_owner","id":1,"client":"<script>"})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"focus_client":"a b"}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"min":[1]}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"max":[1,-2]}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"inc":[1,40000]}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"base":"1x1"}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"icon":-1}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"icon":4294967296}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"urgent":"true"}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"transient_for":-5}})",
        R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"role":5}})",
    };
    for (const char* line : bad)
        EXPECT_FALSE(parseAgentMessage(line)) << line;
    const std::string longRole(Limits{}.maxRoleBytes + 1, 'r');
    EXPECT_FALSE(parseAgentMessage(R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":1,"h":1,"role":")" +
                                   longRole + R"("}})"));
    // Metadata strings are display text: sanitised.
    auto w = parseAgentMessage(
        "{\"type\":\"window_added\",\"window\":{\"id\":1,\"x\":0,\"y\":0,\"w\":1,\"h\":1,\"class\":\"a\\u0007b\","
        "\"transient_for\":1}}");
    ASSERT_TRUE(w);
    EXPECT_EQ(std::get<WindowAdded>(*w).window.wmClass, "a b");
    EXPECT_EQ(std::get<WindowAdded>(*w).window.transientFor, 0u) << "a window cannot be transient for itself";
}

TEST(ProtocolV3, IconRoundTripAndHostileIcons) {
    WindowIcon ic{7, 123, 17, 48, 32, bytes(48 * 32 * 4)};
    auto back = parseAgentMessage(strip(encode(ic)));
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(std::get<WindowIcon>(*back), ic);

    auto with = [](int w, int h, const std::string& data, const char* format = "argb32") {
        return R"({"type":"icon","req":1,"id":5,"serial":1,"w":)" + std::to_string(w) + R"(,"h":)" + std::to_string(h) +
               R"(,"format":")" + format + R"(","data":")" + data + R"("})";
    };
    const std::string px = base64Encode(bytes(2 * 2 * 4));
    EXPECT_TRUE(parseAgentMessage(with(2, 2, px)));
    EXPECT_FALSE(parseAgentMessage(with(2, 3, px))) << "data shorter than w*h*4";
    EXPECT_FALSE(parseAgentMessage(with(1, 2, px))) << "data longer than w*h*4";
    EXPECT_FALSE(parseAgentMessage(with(0, 2, px)));
    EXPECT_FALSE(parseAgentMessage(with(65, 2, px))) << "wider than Limits::maxIconExtent";
    EXPECT_FALSE(parseAgentMessage(with(2, 100000, px)));
    EXPECT_FALSE(parseAgentMessage(with(2, 2, px, "png")));
    EXPECT_FALSE(parseAgentMessage(with(2, 2, px.substr(0, px.size() - 1))));
    EXPECT_FALSE(parseAgentMessage(with(2, 2, "!!!!" + px.substr(4))));
    EXPECT_FALSE(parseAgentMessage(R"({"type":"icon","id":5,"w":2,"h":2,"format":"argb32"})"));
    EXPECT_FALSE(parseAgentMessage(R"({"type":"icon","id":5,"w":2,"h":2,"format":"argb32","data":[1,2,3]})"));
    // A huge base64 body is refused by size before anything is decoded.
    auto big = parseAgentMessage(with(64, 64, std::string(400000, 'A')));
    ASSERT_FALSE(big);
    EXPECT_EQ(big.error().code, ErrorCode::ResourceExhausted);
}

TEST(ProtocolV3, Base64IsStrict) {
    for (std::size_t n : {0u, 1u, 2u, 3u, 4u, 5u, 255u, 256u, 257u}) {
        const auto in = bytes(n, static_cast<std::uint8_t>(n));
        auto out = base64Decode(base64Encode(in), n);
        ASSERT_TRUE(out) << n;
        EXPECT_EQ(*out, in);
        if (n > 0) {
            EXPECT_FALSE(base64Decode(base64Encode(in), n - 1)) << "cap " << n - 1;
        }
    }
    EXPECT_EQ(base64Encode(std::vector<std::uint8_t>{'f', 'o', 'o', 'b', 'a'}), "Zm9vYmE=");
    for (const char* bad :
         {"Zm9v\n", "Zm9", "Zm=v", "Z===", "====", "Zm9v=", "Zh==", "Zm9=", " m9v", "Zm9v Zm9v", "Zm-_"})
        EXPECT_FALSE(base64Decode(bad, 100)) << bad;
    EXPECT_TRUE(base64Decode("Zg==", 100));
    EXPECT_EQ(base64Decode(std::string(4000, 'A'), 100).error().code, ErrorCode::ResourceExhausted);
}

TEST(ProtocolV3, AppCatalogueRoundTripPagingAndLimits) {
    AppList l;
    l.req = 9;
    l.more = true;
    AppEntry a;
    a.id = "firefox.desktop";
    a.name = "Firefox";
    a.genericName = "Web Browser";
    a.comment = "Browse the \"web\"";
    a.categories = {"Network", "WebBrowser"};
    a.iconFormat = IconFormat::Png;
    a.iconWidth = 48;
    a.iconHeight = 48;
    a.icon = fakePng(48, 48);
    AppEntry b;
    b.id = "xterm.desktop";
    b.name = "XTerm";
    b.iconFormat = IconFormat::Argb32;
    b.iconWidth = 16;
    b.iconHeight = 8;
    b.icon = bytes(16 * 8 * 4);
    AppEntry c;
    c.id = "plain.desktop";
    l.apps = {a, b, c};
    auto back = parseAgentMessage(strip(encode(l)));
    ASSERT_TRUE(back) << back.error().message;
    const auto& got = std::get<AppList>(*back);
    EXPECT_EQ(got.req, 9u);
    EXPECT_TRUE(got.more);
    EXPECT_EQ(got.apps, l.apps);
    l.more = false;
    EXPECT_FALSE(std::get<AppList>(*parseAgentMessage(strip(encode(l)))).more);

    // The encoder never produces a line the parser refuses for size: entries that do not fit are left out.
    AppList huge;
    for (int i = 0; i < 400; ++i) {
        AppEntry e = b;
        e.id = "app" + std::to_string(i) + ".desktop";
        e.iconWidth = e.iconHeight = 64;
        e.icon = bytes(64 * 64 * 4);
        huge.apps.push_back(e);
    }
    const std::string line = strip(encode(huge));
    EXPECT_LE(line.size(), Limits{}.maxMessageBytes);
    auto some = parseAgentMessage(line);
    ASSERT_TRUE(some) << some.error().message;
    EXPECT_GT(std::get<AppList>(*some).apps.size(), 10u);
    EXPECT_LT(std::get<AppList>(*some).apps.size(), 400u);

    auto app = [](const std::string& body) { return R"({"type":"apps","req":1,"apps":[)" + body + "]}"; };
    const std::string png = base64Encode(fakePng(48, 48)), bigPng = base64Encode(fakePng(256, 256)),
                      raw = base64Encode(bytes(4 * 4 * 4));
    EXPECT_TRUE(parseAgentMessage(
        app(R"({"id":"a.desktop","name":"A","icon_format":"png","icon_w":48,"icon_h":48,"icon":")" + png + "\"}")));
    const std::string bad[] = {
        R"({"type":"apps","req":1})",
        R"({"type":"apps","req":1,"apps":{}})",
        app(R"("a.desktop")"),
        app(R"({"name":"no id"})"),
        app(R"({"id":"../x.desktop"})"),
        app(R"({"id":"a"})"),
        app(R"({"id":"a.desktop","name":5})"),
        app(R"({"id":"a.desktop","categories":"Network"})"),
        app(R"({"id":"a.desktop","categories":[1]})"),
        app(R"({"id":"a.desktop"},{"id":"a.desktop"})"),                                                 // duplicate
        app(R"({"id":"a.desktop","icon_format":"png","icon_w":48,"icon_h":48,"icon":")" + raw + "\"}"),  // not a PNG
        app(R"({"id":"a.desktop","icon_format":"png","icon_w":48,"icon_h":48,"icon":")" + bigPng +
            "\"}"),  // IHDR says 256
        app(R"({"id":"a.desktop","icon_format":"png","icon_w":256,"icon_h":256,"icon":")" + bigPng + "\"}"),  // > 64
        app(R"({"id":"a.desktop","icon_format":"svg","icon_w":4,"icon_h":4,"icon":")" + raw + "\"}"),
        app(R"({"id":"a.desktop","icon_w":4,"icon_h":4,"icon":")" + raw + "\"}"),   // no format
        app(R"({"id":"a.desktop","icon_format":"argb32","icon":")" + raw + "\"}"),  // no size
        app(R"({"id":"a.desktop","icon_format":"argb32","icon_w":4,"icon_h":5,"icon":")" + raw + "\"}"),
        app(R"({"id":"a.desktop","icon_format":"argb32","icon_w":4,"icon_h":4,"icon":"@@@@"})"),
    };
    for (const auto& line2 : bad)
        EXPECT_FALSE(parseAgentMessage(line2)) << line2.substr(0, 200);
    EXPECT_FALSE(parseAgentMessage(
        app(R"({"id":"a.desktop","name":")" + std::string(Limits{}.maxAppNameBytes + 1, 'n') + "\"}")));
    std::string cats;
    for (std::size_t i = 0; i <= Limits{}.maxAppCategories; ++i)
        cats += std::string(i ? "," : "") + "\"C\"";
    EXPECT_FALSE(parseAgentMessage(app(R"({"id":"a.desktop","categories":[)" + cats + "]}")));
    std::string many;
    for (std::size_t i = 0; i <= Limits{}.maxAppsPerMessage; ++i)
        many += std::string(i ? "," : "") + R"({"id":"a)" + std::to_string(i) + R"(.desktop"})";
    EXPECT_EQ(parseAgentMessage(app(many)).error().code, ErrorCode::ResourceExhausted);
    // Names are display text.
    auto spoof = parseAgentMessage(app("{\"id\":\"a.desktop\",\"name\":\"Safe\xE2\x80\xAEx\"}"));
    ASSERT_TRUE(spoof);
    EXPECT_EQ(std::get<AppList>(*spoof).apps[0].name, "Safex");
}

TEST(ProtocolV3, StatsRoundTripAndHostileStats) {
    HostStats s;
    s.load1 = 0.42;
    s.load5 = 0.3;
    s.load15 = 12.25;
    s.cpus = 16;
    s.cpuPercent = 7.5;
    s.memTotal = 67430191104ull;
    s.memAvailable = 31234567168ull;
    s.swapTotal = 8589930496ull;
    s.swapFree = 8589930496ull;
    s.uptimeSeconds = 1234567;
    s.hostname = "build-box";
    s.windows = 12;
    auto back = parseAgentMessage(strip(encode(s)));
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(std::get<HostStats>(*back), s);
    // Integers are fine where the sketch shows decimals.
    auto ints = parseAgentMessage(R"({"type":"stats","load":[1,0,2],"cpus":4,"cpu_pct":100})");
    ASSERT_TRUE(ints) << ints.error().message;
    EXPECT_EQ(std::get<HostStats>(*ints).load1, 1.0);
    EXPECT_EQ(std::get<HostStats>(*ints).cpuPercent, 100.0);
    // Non-finite values cannot be produced by the encoder.
    HostStats nan;
    nan.load1 = std::nan("");
    nan.cpuPercent = 1e300;
    auto fixed = parseAgentMessage(strip(encode(nan)));
    ASSERT_TRUE(fixed) << encode(nan);
    EXPECT_EQ(std::get<HostStats>(*fixed).cpuPercent, 100.0);
    const char* bad[] = {
        R"({"type":"stats"})",
        R"({"type":"stats","load":[0.1,0.2]})",
        R"({"type":"stats","load":[0.1,0.2,"0.3"]})",
        R"({"type":"stats","load":[0.1,0.2,-0.3]})",
        R"({"type":"stats","load":[0.1,0.2,1e999]})",
        R"({"type":"stats","load":[0.1,0.2,0.3],"cpu_pct":100.5})",
        R"({"type":"stats","load":[0.1,0.2,0.3],"cpu_pct":-1})",
        R"({"type":"stats","load":[0.1,0.2,0.3],"cpu_pct":"7"})",
        R"({"type":"stats","load":[0.1,0.2,0.3],"cpus":-1})",
        R"({"type":"stats","load":[0.1,0.2,0.3],"mem_total":-5})",
        R"({"type":"stats","load":[0.1,0.2,0.3],"mem_total":1.5})",
        R"({"type":"stats","load":[0.1,0.2,0.3],"mem_total":99999999999999999999})",
        R"({"type":"stats","load":[0.1,0.2,0.3],"hostname":5})",
    };
    for (const char* line : bad)
        EXPECT_FALSE(parseAgentMessage(line)) << line;
    EXPECT_FALSE(parseAgentMessage(R"({"type":"stats","load":[0,0,0],"hostname":")" + std::string(300, 'h') + "\"}"));
}

TEST(ProtocolV3, SizeHintsConstrainSizes) {
    EXPECT_EQ(constrainSize({}, {640, 480}), (Size{640, 480}));
    EXPECT_EQ(constrainSize({}, {0, -5}), (Size{1, 1}));
    const SizeHints term{{20, 30}, {0, 0}, {6, 13}, {4, 4}};  // xterm-like: base 4x4, 6x13 cells
    EXPECT_EQ(constrainSize(term, {490, 320}), (Size{4 + 81 * 6, 4 + 24 * 13}));
    EXPECT_EQ(constrainSize(term, {484, 316}), (Size{484, 316})) << "an exact multiple is kept";
    EXPECT_EQ(constrainSize(term, {1, 1}), (Size{22, 30})) << "never below the minimum";
    const SizeHints fixed{{300, 200}, {300, 200}, {}, {}};
    EXPECT_EQ(constrainSize(fixed, {1000, 10}), (Size{300, 200}));
    const SizeHints capped{{100, 100}, {500, 400}, {}, {}};
    EXPECT_EQ(constrainSize(capped, {800, 50}), (Size{500, 100}));
    const SizeHints noBase{{10, 10}, {}, {8, 8}, {}};  // base defaults to min
    EXPECT_EQ(constrainSize(noBase, {31, 26}), (Size{26, 26}));
    // Nonsense hints from a hostile window never produce a non-positive or overflowing size.
    const SizeHints junk{{-5, 0}, {-1, 3}, {0x7fffffff, -4}, {-100, 0x7fffffff}};
    const Size j = constrainSize(junk, {0x7fffffff, 0x7fffffff});
    EXPECT_GE(j.w, 1);
    EXPECT_GE(j.h, 1);
}

// Fuzz-style: mutated valid v3 lines must never crash, hang, or yield values outside the documented bounds.
TEST(ProtocolV3, MutatedMessagesNeverEscapeTheLimits) {
    AppList apps;
    AppEntry e;
    e.id = "a.desktop";
    e.name = "A";
    e.categories = {"X"};
    e.iconFormat = IconFormat::Argb32;
    e.iconWidth = e.iconHeight = 2;
    e.icon = bytes(16);
    apps.apps = {e};
    Request hello;
    hello.kind = Request::Kind::Hello;
    hello.hello.version = 3;
    hello.hello.client = {"id-1", "n", "#010203"};
    Request launch;
    launch.kind = Request::Kind::Launch;
    launch.app = "a.desktop";
    Request maxi;
    maxi.kind = Request::Kind::Maximise;
    maxi.window = 5;
    maxi.rect = {0, 0, 100, 100};
    HostStats st;
    st.hostname = "h";
    const std::vector<std::string> agentSeeds = {
        strip(encode(WindowAdded{1, v3Window()})),
        strip(encode(Presence{{{"a", "A", "#000000", true, true}}})),
        strip(encode(FocusOwner{5, "a"})),
        strip(encode(WindowIcon{1, 5, 2, 2, 2, bytes(16)})),
        strip(encode(apps)),
        strip(encode(st)),
    };
    const std::vector<std::string> requestSeeds = {strip(encode(hello)), strip(encode(launch)), strip(encode(maxi))};
    std::mt19937 rng(20261205);
    const Limits lim;
    const char alphabet[] = "{}[]\",:0123456789-.eE\\ \x01\xff/tfn=AZ#";
    auto mutate = [&](std::string s) {
        const int edits = 1 + static_cast<int>(rng() % 4);
        for (int i = 0; i < edits && !s.empty(); ++i) {
            const std::size_t at = rng() % s.size();
            switch (rng() % 4) {
                case 0:
                    s[at] = alphabet[rng() % (sizeof alphabet - 1)];
                    break;
                case 1:
                    s.erase(at, 1 + rng() % 3);
                    break;
                case 2:
                    s.insert(at, 1, alphabet[rng() % (sizeof alphabet - 1)]);
                    break;
                default:
                    s.insert(at, s.substr(at, rng() % 24));
                    break;
            }
        }
        return s;
    };
    int accepted = 0;
    for (int i = 0; i < 60000; ++i) {
        if (auto m = parseAgentMessage(mutate(agentSeeds[rng() % agentSeeds.size()]), lim)) {
            ++accepted;
            if (auto* ic = std::get_if<WindowIcon>(&*m)) {
                ASSERT_LE(ic->width, lim.maxIconExtent);
                ASSERT_LE(ic->height, lim.maxIconExtent);
                ASSERT_EQ(ic->argb.size(),
                          static_cast<std::size_t>(ic->width) * static_cast<std::size_t>(ic->height) * 4);
            } else if (auto* l = std::get_if<AppList>(&*m)) {
                for (const auto& a : l->apps) {
                    ASSERT_TRUE(validDesktopId(a.id));
                    ASSERT_LE(a.icon.size(), std::max<std::size_t>(lim.maxPngIconBytes, 64 * 64 * 4));
                    ASSERT_LE(a.categories.size(), lim.maxAppCategories);
                }
            } else if (auto* p = std::get_if<Presence>(&*m)) {
                for (const auto& c : p->clients)
                    ASSERT_TRUE(validClientId(c.id));
            } else if (auto* f = std::get_if<FocusOwner>(&*m)) {
                ASSERT_TRUE(f->client.empty() || validClientId(f->client));
            } else if (auto* w = std::get_if<WindowAdded>(&*m)) {
                ASSERT_TRUE(w->window.focusClient.empty() || validClientId(w->window.focusClient));
                ASSERT_LE(w->window.hints.max.w, lim.maxDimension);
                ASSERT_GE(w->window.hints.inc.h, 0);
            } else if (auto* s = std::get_if<HostStats>(&*m)) {
                ASSERT_GE(s->cpuPercent, 0.0);
                ASSERT_LE(s->cpuPercent, 100.0);
            }
        }
        if (auto r = parseRequest(mutate(requestSeeds[rng() % requestSeeds.size()]), lim)) {
            ++accepted;
            if (r->kind == Request::Kind::Launch) {
                ASSERT_TRUE(validDesktopId(r->app)) << r->app;
            }
            if (r->kind == Request::Kind::Hello && r->hello.version >= 3) {
                ASSERT_TRUE(validClientId(r->hello.client.id));
                ASSERT_TRUE(validClientColor(r->hello.client.color));
            }
            if (r->kind == Request::Kind::Maximise) {
                ASSERT_LE(r->rect.w, lim.maxDimension);
                ASSERT_GE(r->rect.w, 0);
            }
        }
    }
    EXPECT_GT(accepted, 100)
        << "the mutations should leave some messages valid, or the bounds checks above prove nothing";
}

TEST(ProtocolV3, AppVolumeIsBoundedAndAbsentOnOlderConnections) {
    auto w = v3Window();
    w.volumePercent = 63;
    w.audioMuted = true;
    auto back = parseAgentMessage(strip(encode(WindowChanged{4, w})));
    ASSERT_TRUE(back);
    EXPECT_EQ(std::get<WindowChanged>(*back).window, w);
    EXPECT_EQ(encode(WindowChanged{4, w}, 2).find("volume"), std::string::npos);
    Request command;
    command.kind = Request::Kind::SetAppVolume;
    command.window = 42;
    for (int level : {-1, 0, 37, 100, 101}) {
        command.volumePercent = level;
        auto parsed = parseRequest(strip(encode(command)));
        ASSERT_EQ(bool(parsed), level >= 0 && level <= 100);
        if (parsed) {
            EXPECT_EQ(*parsed, command);
        }
    }
    EXPECT_FALSE(parseRequest(R"({"type":"set_app_volume","id":42})"));
}

TEST(ProtocolV3, AudioActionsAddressOnlyTheWindow) {
    for (const auto kind : {Request::Kind::MuteApp, Request::Kind::UnmuteApp}) {
        Request command;
        command.kind = kind;
        command.window = 42;
        command.req = 7;
        auto parsed = parseRequest(strip(encode(command)));
        ASSERT_TRUE(parsed);
        EXPECT_EQ(parsed->kind, kind);
        EXPECT_EQ(parsed->window, 42u);
        EXPECT_EQ(parsed->req, 7u);
    }
}
