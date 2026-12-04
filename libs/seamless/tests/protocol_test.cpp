#include "rws/seamless/protocol.h"

#include <gtest/gtest.h>

using namespace rws::seamless;
using rws::ErrorCode;

namespace {
RemoteWindow sample() {
    RemoteWindow w;
    w.id = 0x2a00007;
    w.title = "vim — notes.txt";
    w.appId = "XTerm";
    w.pid = 4242;
    w.rect = {-10, 30, 644, 388};
    w.frame = {1, 1, 22, 1};
    w.state.focused = true;
    w.state.maximised = true;
    w.state.occluded = true;
    w.stacking = 3;
    w.parent = 0x2a00001;
    w.type = WindowType::Dialog;
    return w;
}
std::string strip(std::string s) {
    EXPECT_FALSE(s.empty());
    EXPECT_EQ(s.back(), '\n');
    s.pop_back();
    EXPECT_EQ(s.find('\n'), std::string::npos);
    return s;
}
}  // namespace

TEST(Protocol, RoundTripAllAgentMessages) {
    Hello h{1, "rws-seamless-agent/0.1", SeamlessMode::RegionCarved, {"window_list", "focus"}, 1920, 1080};
    auto r = parseAgentMessage(strip(encode(h)));
    ASSERT_TRUE(r) << r.error().message;
    const auto& h2 = std::get<Hello>(*r);
    EXPECT_EQ(h2.agent, h.agent);
    EXPECT_EQ(h2.mode, SeamlessMode::RegionCarved);
    EXPECT_EQ(h2.caps, h.caps);
    EXPECT_EQ(h2.desktopWidth, 1920);

    DesktopSnapshot s;
    s.seq = 9;
    s.desktopWidth = 800;
    s.desktopHeight = 600;
    s.windows = {sample()};
    s.windows.push_back(sample());
    s.windows[1].id = 5;
    r = parseAgentMessage(strip(encode(s)));
    ASSERT_TRUE(r) << r.error().message;
    const auto& s2 = std::get<DesktopSnapshot>(*r);
    EXPECT_EQ(s2.seq, 9u);
    ASSERT_EQ(s2.windows.size(), 2u);
    EXPECT_EQ(s2.windows[0], sample());

    r = parseAgentMessage(strip(encode(WindowAdded{3, sample()})));
    ASSERT_TRUE(r);
    EXPECT_EQ(std::get<WindowAdded>(*r).window, sample());
    r = parseAgentMessage(strip(encode(WindowChanged{4, sample()})));
    ASSERT_TRUE(r);
    EXPECT_EQ(std::get<WindowChanged>(*r).seq, 4u);
    r = parseAgentMessage(strip(encode(WindowRemoved{5, 77})));
    ASSERT_TRUE(r);
    EXPECT_EQ(std::get<WindowRemoved>(*r).id, 77u);
    r = parseAgentMessage(strip(encode(RequestResult{6, false, "not_found"})));
    ASSERT_TRUE(r);
    EXPECT_EQ(std::get<RequestResult>(*r).error, "not_found");
    EXPECT_FALSE(std::get<RequestResult>(*r).ok);
}

TEST(Protocol, RoundTripRequests) {
    for (auto k : {Request::Kind::Focus, Request::Kind::Raise, Request::Kind::Close, Request::Kind::Minimise,
                   Request::Kind::MoveResize, Request::Kind::Snapshot}) {
        Request q;
        q.kind = k;
        q.req = 11;
        if (k != Request::Kind::Snapshot) q.window = 99;
        if (k == Request::Kind::MoveResize) q.rect = {-5, 6, 700, 800};
        auto r = parseRequest(strip(encode(q)));
        ASSERT_TRUE(r) << toString(k) << ": " << r.error().message;
        EXPECT_EQ(*r, q);
    }
}

TEST(Protocol, NoKillRequestExists) {
    for (const char* t : {"kill", "terminate", "signal", "exec", "destroy"}) {
        auto r = parseRequest(std::string(R"({"type":")") + t + R"(","req":1,"id":5})");
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::Unsupported);
    }
}

TEST(Protocol, EncoderMakesHostileTitlesSafe) {
    RemoteWindow w = sample();
    w.title = std::string(5000, 'x') + "\xC3";              // over-long, ends in a truncated code point
    w.appId = std::string("bad\xFF\xFEutf8\x01") + "\n{\"type\":\"hello\"}";  // invalid UTF-8 + line injection
    const std::string line = strip(encode(WindowAdded{1, w}));  // strip() asserts a single line
    auto r = parseAgentMessage(line);
    ASSERT_TRUE(r) << r.error().message;
    const auto& got = std::get<WindowAdded>(*r).window;
    EXPECT_LE(got.title.size(), Limits{}.maxTitleBytes);
    EXPECT_EQ(got.appId.find('\n'), std::string::npos);
    EXPECT_EQ(got.appId.find('\x01'), std::string::npos);
}

TEST(Protocol, SanitizeStripsControlsAndBidiOverrides) {
    EXPECT_EQ(sanitizeDisplayText("a\tb\nc\x7f"), "a b c ");
    EXPECT_EQ(sanitizeDisplayText("safe\xE2\x80\xAEgnp.exe"), "safegnp.exe");      // U+202E RLO
    EXPECT_EQ(sanitizeDisplayText("x\xE2\x81\xA6y\xE2\x81\xA9z"), "xyz");          // LRI / PDI
    EXPECT_EQ(sanitizeDisplayText("\xC2\x9B[31m"), "[31m");                        // C1 CSI
    EXPECT_EQ(sanitizeDisplayText("caf\xC3\xA9 \xE2\x80\x94 ok"), "caf\xC3\xA9 \xE2\x80\x94 ok");
    auto r = parseAgentMessage(
        R"({"type":"window_added","window":{"id":1,"title":"PROD‮\u0007 db","x":0,"y":0,"w":1,"h":1}})");
    ASSERT_TRUE(r);
    EXPECT_EQ(std::get<WindowAdded>(*r).window.title, "PROD  db");
}

struct Hostile {
    const char* name;
    std::string input;
    ErrorCode expected;
};

TEST(Protocol, HostileAgentInputTable) {
    const std::string win = R"("x":0,"y":0,"w":10,"h":10)";
    std::string manyWindows = R"({"type":"snapshot","desktop":{"w":10,"h":10},"windows":[)";
    for (int i = 1; i <= 513; ++i) manyWindows += (i > 1 ? "," : "") + std::string(R"({"id":)") + std::to_string(i) + "," + win + "}";
    manyWindows += "]}";
    std::string manyCaps = R"({"type":"hello","version":1,"mode":"region_carved","desktop":{"w":1,"h":1},"caps":[)";
    for (int i = 0; i < 33; ++i) manyCaps += (i ? "," : "") + std::string("\"c\"");
    manyCaps += "]}";
    const std::vector<Hostile> table = {
        {"empty", "", ErrorCode::ProtocolError},
        {"garbage", "\x01\x02\xff\xfe", ErrorCode::ProtocolError},
        {"not object", "[1,2,3]", ErrorCode::ProtocolError},
        {"bare string", R"("hello")", ErrorCode::ProtocolError},
        {"truncated", R"({"type":"hello","version":1)", ErrorCode::ProtocolError},
        {"trailing junk", R"({"type":"window_removed","id":1} {"x":1})", ErrorCode::ProtocolError},
        {"missing type", R"({"id":1})", ErrorCode::ProtocolError},
        {"type not string", R"({"type":7})", ErrorCode::ProtocolError},
        {"unknown type", R"({"type":"run_command","cmd":"rm -rf /"})", ErrorCode::Unsupported},
        {"bad version", R"({"type":"hello","version":2,"mode":"region_carved","desktop":{"w":1,"h":1}})", ErrorCode::Unsupported},
        {"version string", R"({"type":"hello","version":"1","mode":"region_carved","desktop":{"w":1,"h":1}})", ErrorCode::ProtocolError},
        {"hello no desktop", R"({"type":"hello","version":1,"mode":"region_carved"})", ErrorCode::ProtocolError},
        {"desktop zero", R"({"type":"hello","version":1,"mode":"region_carved","desktop":{"w":0,"h":1}})", ErrorCode::ProtocolError},
        {"desktop huge", R"({"type":"hello","version":1,"mode":"region_carved","desktop":{"w":99999999,"h":1}})", ErrorCode::ProtocolError},
        {"too many caps", manyCaps, ErrorCode::ResourceExhausted},
        {"cap too long", R"({"type":"hello","version":1,"mode":"x","desktop":{"w":1,"h":1},"caps":[")" + std::string(49, 'a') + R"("]})", ErrorCode::ResourceExhausted},
        {"agent too long", R"({"type":"hello","version":1,"mode":"x","desktop":{"w":1,"h":1},"agent":")" + std::string(129, 'a') + R"("})", ErrorCode::ResourceExhausted},
        {"too many windows", manyWindows, ErrorCode::ResourceExhausted},
        {"duplicate ids", R"({"type":"snapshot","desktop":{"w":10,"h":10},"windows":[{"id":1,)" + win + R"(},{"id":1,)" + win + "}]}", ErrorCode::ProtocolError},
        {"windows not array", R"({"type":"snapshot","desktop":{"w":10,"h":10},"windows":{"0":1}})", ErrorCode::ProtocolError},
        {"window not object", R"({"type":"snapshot","desktop":{"w":10,"h":10},"windows":[5]})", ErrorCode::ProtocolError},
        {"id zero", R"({"type":"window_added","window":{"id":0,)" + win + "}}", ErrorCode::ProtocolError},
        {"id negative", R"({"type":"window_added","window":{"id":-4,)" + win + "}}", ErrorCode::ProtocolError},
        {"id float", R"({"type":"window_added","window":{"id":1.5,)" + win + "}}", ErrorCode::ProtocolError},
        {"id huge", R"({"type":"window_added","window":{"id":18446744073709551615,)" + win + "}}", ErrorCode::ProtocolError},
        {"id overflow", R"({"type":"window_added","window":{"id":1e999,)" + win + "}}", ErrorCode::ProtocolError},
        {"missing geometry", R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":10}})", ErrorCode::ProtocolError},
        {"negative width", R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":-10,"h":5}})", ErrorCode::ProtocolError},
        {"width huge", R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":2147483647,"h":5}})", ErrorCode::ProtocolError},
        {"x int-min", R"({"type":"window_added","window":{"id":1,"x":-9223372036854775808,"y":0,"w":1,"h":5}})", ErrorCode::ProtocolError},
        {"title too long", R"({"type":"window_added","window":{"id":1,"title":")" + std::string(513, 'a') + R"(",)" + win + "}}", ErrorCode::ResourceExhausted},
        {"title not string", R"({"type":"window_added","window":{"id":1,"title":{"a":1},)" + win + "}}", ErrorCode::ProtocolError},
        {"title invalid utf8", std::string(R"({"type":"window_added","window":{"id":1,"title":"a)") + "\xff\xfe" + R"(",)" + win + "}}", ErrorCode::ProtocolError},
        {"title raw newline", std::string(R"({"type":"window_added","window":{"id":1,"title":"a)") + "\x01" + R"(",)" + win + "}}", ErrorCode::ProtocolError},
        {"frame wrong arity", R"({"type":"window_added","window":{"id":1,"frame":[1,2,3],)" + win + "}}", ErrorCode::ProtocolError},
        {"frame negative", R"({"type":"window_added","window":{"id":1,"frame":[1,2,-3,4],)" + win + "}}", ErrorCode::ProtocolError},
        {"frame huge", R"({"type":"window_added","window":{"id":1,"frame":[1,2,3,18446744073709551615],)" + win + "}}", ErrorCode::ProtocolError},
        {"state not array", R"({"type":"window_added","window":{"id":1,"state":"focused",)" + win + "}}", ErrorCode::ProtocolError},
        {"state too many", R"({"type":"window_added","window":{"id":1,"state":["a","a","a","a","a","a","a","a","a","a","a","a","a","a","a","a","a"],)" + win + "}}", ErrorCode::ProtocolError},
        {"state non-string", R"({"type":"window_added","window":{"id":1,"state":[1],)" + win + "}}", ErrorCode::ProtocolError},
        {"removed no id", R"({"type":"window_removed","seq":1})", ErrorCode::ProtocolError},
        {"result ok not bool", R"({"type":"result","req":1,"ok":"yes"})", ErrorCode::ProtocolError},
        {"deep nesting", R"({"type":"hello","a":)" + std::string(100000, '[') + std::string(100000, ']') + "}", ErrorCode::ResourceExhausted},
        {"oversized", R"({"type":"hello","pad":")" + std::string((1u << 20) + 1, 'a') + R"("})", ErrorCode::ResourceExhausted},
    };
    for (const auto& c : table) {
        auto r = parseAgentMessage(c.input);
        ASSERT_FALSE(r) << c.name;
        EXPECT_EQ(r.error().code, c.expected) << c.name << ": " << r.error().message;
    }
}

TEST(Protocol, LenientWhereSafe) {
    // Unknown fields / state flags / window types are ignored; optional fields default.
    auto r = parseAgentMessage(
        R"({"type":"window_added","future":{"a":[1]},"window":{"id":1,"x":-5,"y":0,"w":10,"h":10,"state":["mapped","sticky"],"type":"hologram","parent":1}})");
    ASSERT_TRUE(r) << r.error().message;
    const auto& w = std::get<WindowAdded>(*r).window;
    EXPECT_TRUE(w.state.mapped);
    EXPECT_FALSE(w.state.focused);
    EXPECT_EQ(w.type, WindowType::Unknown);
    EXPECT_EQ(w.parent, 0u);  // self-parent is dropped
    EXPECT_TRUE(w.session.isNil());  // never from the wire
    // No "state" key at all means not mapped.
    r = parseAgentMessage(R"({"type":"window_added","window":{"id":1,"x":0,"y":0,"w":10,"h":10}})");
    ASSERT_TRUE(r);
    EXPECT_FALSE(std::get<WindowAdded>(*r).window.state.mapped);
}

TEST(Protocol, HostileRequestTable) {
    const std::vector<Hostile> table = {
        {"empty", "", ErrorCode::ProtocolError},
        {"no id", R"({"type":"focus","req":1})", ErrorCode::ProtocolError},
        {"id zero", R"({"type":"close","req":1,"id":0})", ErrorCode::ProtocolError},
        {"id string", R"({"type":"close","req":1,"id":"7"})", ErrorCode::ProtocolError},
        {"move missing w", R"({"type":"move_resize","req":1,"id":7,"x":0,"y":0,"h":5})", ErrorCode::ProtocolError},
        {"move zero size", R"({"type":"move_resize","req":1,"id":7,"x":0,"y":0,"w":0,"h":5})", ErrorCode::ProtocolError},
        {"move huge", R"({"type":"move_resize","req":1,"id":7,"x":0,"y":0,"w":40000,"h":5})", ErrorCode::ProtocolError},
        {"move far", R"({"type":"move_resize","req":1,"id":7,"x":-70000,"y":0,"w":4,"h":5})", ErrorCode::ProtocolError},
        {"req negative", R"({"type":"focus","req":-1,"id":7})", ErrorCode::ProtocolError},
        {"unknown", R"({"type":"shell","req":1,"id":7})", ErrorCode::Unsupported},
    };
    for (const auto& c : table) {
        auto r = parseRequest(c.input);
        ASSERT_FALSE(r) << c.name;
        EXPECT_EQ(r.error().code, c.expected) << c.name << ": " << r.error().message;
    }
}

TEST(LineFramer, SplitsAcrossChunksAndSkipsBlankLines) {
    LineFramer f(64);
    ASSERT_TRUE(f.feed("{\"a\":1}\n\n{\"b\""));
    EXPECT_EQ(f.next(), "{\"a\":1}");
    EXPECT_EQ(f.next(), std::nullopt);
    ASSERT_TRUE(f.feed(":2}\r\n{\"c\":3}\n"));
    EXPECT_EQ(f.next(), "{\"b\":2}");
    EXPECT_EQ(f.next(), "{\"c\":3}");
    EXPECT_EQ(f.next(), std::nullopt);
}

TEST(LineFramer, RejectsUnboundedLineAndStaysFailed) {
    LineFramer f(16);
    ASSERT_TRUE(f.feed("0123456789"));
    auto st = f.feed("0123456789");
    ASSERT_FALSE(st);
    EXPECT_EQ(st.error().code, ErrorCode::ResourceExhausted);
    EXPECT_TRUE(f.failed());
    EXPECT_FALSE(f.feed("ok\n"));
    EXPECT_EQ(f.next(), std::nullopt);
}

TEST(LineFramer, OversizedCompleteLineInOneChunkFails) {
    LineFramer f(8);
    ASSERT_TRUE(f.feed("short\n0123456789ABCDEF\nx\n"));  // trailing partial is small
    EXPECT_EQ(f.next(), "short");
    EXPECT_EQ(f.next(), std::nullopt);
    EXPECT_TRUE(f.failed());
}
