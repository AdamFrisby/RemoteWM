// Protocol v4 (ADR 0012): drop / drag-out requests, drag_source, hello extensions, transfer binary messages.
#include <gtest/gtest.h>

#include <random>

#include "remotewm/seamless/desktop_channel.h"
#include "remotewm/seamless/protocol.h"
#include "remotewm/transfer/messages.h"

using namespace remotewm::seamless;
using remotewm::ErrorCode;

namespace {
const std::string kId = "0123456789abcdef0123456789abcdef";
}

TEST(ProtocolV4, DesktopMessagesAreDirectionalAndBounded) {
    using D = DesktopPacket;
    const std::string token(16, 'x');
    const auto wire = D{D::Write, D::Text, token, "hello"}.encode().substr(8);
    const auto packet = D::parse(wire, false);
    ASSERT_TRUE(packet);
    EXPECT_EQ(packet->token, token);
    EXPECT_EQ(packet->data, "hello");
    EXPECT_FALSE(D::parse(wire, true));
    EXPECT_FALSE(D::parse(wire.substr(0, 17), false));
    EXPECT_FALSE(D::parse(wire + std::string(D::maxData, 'x'), false));
    D audio{D::Playback, 0, {}, std::string(9600, 'x')};
    EXPECT_TRUE(audio.valid(true));
    EXPECT_FALSE(audio.valid(false));
    audio.data.pop_back();
    EXPECT_FALSE(audio.valid(true));
    audio.data.resize(9604);
    EXPECT_FALSE(audio.valid(true));
    D subscribe{D::Subscribe, 3, {}, {}};
    EXPECT_TRUE(subscribe.valid(false));
    EXPECT_FALSE(subscribe.valid(true));
    D mic{D::Microphone, 0, {}, std::string(640, 'm')};
    EXPECT_TRUE(mic.valid(false));
    EXPECT_FALSE(mic.valid(true));
    mic.data.resize(641);
    EXPECT_FALSE(mic.valid(false));
    mic.data.resize(1922);
    EXPECT_FALSE(mic.valid(false));
    subscribe.flags = 15;
    EXPECT_TRUE(subscribe.valid(false));
    subscribe.flags = 16;
    EXPECT_FALSE(subscribe.valid(false));
}

TEST(ProtocolV4, OnlyWebLinks) {
    using D = DesktopPacket;
    D link{D::OpenWebLink, 0, {}, "https://app.example:8443/view?q=hello%20world#part"};
    EXPECT_TRUE(link.valid(false));
    EXPECT_FALSE(link.valid(true));
    for (const auto* value : {"file:///C:/local", "https://", "https://user@site/", "https://server:99999",
                              "http://host/\"arguments", "http://host\\path", "http://site/%00",
                              "http://site/%0d%0A", "http://site/%zz", "http://host/a b"}) {
        link.data = value;
        EXPECT_FALSE(link.valid(false)) << value;
    }
    link.data = "http://site/" + std::string(4096, 'a');
    EXPECT_FALSE(link.valid(false));
}

TEST(ProtocolV4, TransferIds) {
    EXPECT_TRUE(validTransferId(kId));
    EXPECT_FALSE(validTransferId(std::string(32, '0')));
    EXPECT_FALSE(validTransferId("0123456789ABCDEF0123456789abcdef"));
    EXPECT_FALSE(validTransferId("../../../../../../../etc/passwd00"));
    EXPECT_FALSE(validTransferId(kId + "0"));
}

TEST(ProtocolV4, RequestsRoundTrip) {
    Request drop;
    drop.kind = Request::Kind::Drop;
    drop.req = 5;
    drop.window = 123;
    drop.point = {10, -20};
    drop.transfer = kId;
    drop.dropActions = kDropCopy | kDropMove | kDropLink;
    Request out;
    out.kind = Request::Kind::DragOut;
    out.req = 6;
    out.window = 9;
    out.point = {-3, 40};
    out.buttons = 1;
    Request end;
    end.kind = Request::Kind::DragOutEnd;
    end.req = 7;
    end.transfer = kId;
    end.dropped = true;
    for (const Request& r : {drop, out, end}) {
        const std::string line = encode(r);
        auto back = parseRequest(line.substr(0, line.size() - 1));
        ASSERT_TRUE(back) << line << ": " << back.error().message;
        EXPECT_EQ(*back, r) << line;
    }
    EXPECT_NE(encode(drop).find("\"actions\":[\"copy\",\"move\",\"link\"]"), std::string::npos);
}

TEST(ProtocolV4, HelloExtensions) {
    Request h;
    h.kind = Request::Kind::Hello;
    h.req = 1;
    h.hello.version = 4;
    h.hello.client = {"c1", "Laptop", "#112233"};
    h.hello.transfer = h.hello.transferOnly = true;
    const std::string line = encode(h);
    EXPECT_NE(line.find("\"role\":\"transfer\""), std::string::npos);
    auto back = parseRequest(line.substr(0, line.size() - 1));
    ASSERT_TRUE(back);
    EXPECT_EQ(*back, h);
    // A v3 hello never carries the v4 keys, and a v3 parser ignores them.
    h.hello.version = 3;
    h.hello.transfer = h.hello.transferOnly = false;
    EXPECT_EQ(encode(h).find("transfer"), std::string::npos);
    EXPECT_FALSE(parseRequest(
        R"({"type":"hello","req":1,"version":4,"client":{"id":"a","name":"b","color":"#000000"},"role":"admin"})"));
    HelloAck ack;
    ack.req = 1;
    ack.version = 4;
    ack.transfer = ack.lazy = true;
    const std::string al = encode(ack);
    auto ab = parseAgentMessage(al.substr(0, al.size() - 1));
    ASSERT_TRUE(ab);
    EXPECT_TRUE(std::get<HelloAck>(*ab).transfer);
    EXPECT_TRUE(std::get<HelloAck>(*ab).lazy);
}

TEST(ProtocolV4, DragSourceRoundTripAndLimits) {
    DragSource d{6, kId, 3, 12345};
    const std::string line = encode(d);
    auto back = parseAgentMessage(line.substr(0, line.size() - 1));
    ASSERT_TRUE(back);
    EXPECT_EQ(std::get<DragSource>(*back), d);
    EXPECT_FALSE(parseAgentMessage(R"({"type":"drag_source","req":6,"transfer":"zz","files":3,"bytes":1})"));
    EXPECT_FALSE(
        parseAgentMessage(R"({"type":"drag_source","req":6,"transfer":")" + kId + R"(","files":99999999,"bytes":1})"));
    EXPECT_FALSE(
        parseAgentMessage(R"({"type":"drag_source","req":6,"transfer":")" + kId + R"(","files":1,"bytes":-1})"));
}

TEST(ProtocolV4, HostileRequestsAreRejected) {
    for (
        const char* bad : {
            R"({"type":"drop","req":1,"id":1,"x":0,"y":0})",                      // no transfer
            R"({"type":"drop","req":1,"id":1,"x":0,"y":0,"transfer":"../etc"})",  // bad id
            R"({"type":"drop","req":1,"id":0,"x":0,"y":0,"transfer":"0123456789abcdef0123456789abcdef"})",  // window 0
            R"({"type":"drop","req":1,"id":1,"x":99999999,"y":0,"transfer":"0123456789abcdef0123456789abcdef"})",
            R"({"type":"drop","req":1,"id":1,"x":0,"y":0,"transfer":"0123456789abcdef0123456789abcdef","actions":"copy"})",
            R"({"type":"drag_out","req":1,"id":1,"x":0,"y":0,"buttons":8})",
            R"({"type":"drag_out_end","req":1,"transfer":"0123456789abcdef0123456789abcdef"})",  // no drop flag
        })
        EXPECT_FALSE(parseRequest(bad)) << bad;
    auto unknownAction = parseRequest(
        R"({"type":"drop","req":1,"id":1,"x":0,"y":0,"transfer":"0123456789abcdef0123456789abcdef","actions":["ask"]})");
    ASSERT_TRUE(unknownAction);
    EXPECT_EQ(unknownAction->dropActions, 0);
}

TEST(ProtocolV4, TransferMessagesTravelAsBinaryType3) {
    const auto id = remotewm::transfer::TransferId::random();
    const auto payload = remotewm::transfer::encode(
        remotewm::transfer::ReadRequest{id, 1, 2, 3, 4, remotewm::transfer::Priority::Demand});
    const std::string wire =
        std::string("{\"type\":\"result\",\"req\":1,\"ok\":true}\n") + encodeTransferMessage(payload) + encode(Sync{1});
    StreamFramer f;
    f.enableBinary();
    ASSERT_TRUE(f.feed(wire));
    auto a = f.next();
    ASSERT_TRUE(a && std::holds_alternative<std::string>(*a));
    auto b = f.next();
    ASSERT_TRUE(b && std::holds_alternative<BinaryMessage>(*b));
    const auto& bin = std::get<BinaryMessage>(*b);
    EXPECT_EQ(bin.type, static_cast<std::uint8_t>(BinaryType::Transfer));
    auto m = remotewm::transfer::decode(
        std::span(reinterpret_cast<const std::uint8_t*>(bin.payload.data()), bin.payload.size()));
    ASSERT_TRUE(m);
    EXPECT_EQ(std::get<remotewm::transfer::ReadRequest>(*m).offset, 3u);
    auto c = f.next();
    ASSERT_TRUE(c && std::holds_alternative<std::string>(*c));
}

TEST(ProtocolV4, FuzzedV4RequestsNeverCrash) {
    std::mt19937 rng(42);
    const std::vector<std::string> seeds = {
        R"({"type":"drop","req":5,"id":123,"x":10,"y":20,"transfer":"0123456789abcdef0123456789abcdef","actions":["copy","move"]})",
        R"({"type":"drag_out","req":6,"id":123,"x":-3,"y":40,"buttons":1})",
        R"({"type":"drag_out_end","req":7,"transfer":"0123456789abcdef0123456789abcdef","drop":true})",
        R"({"type":"drag_source","req":6,"transfer":"0123456789abcdef0123456789abcdef","files":3,"bytes":12345})",
    };
    for (int i = 0; i < 20000; ++i) {
        std::string s = seeds[static_cast<std::size_t>(i) % seeds.size()];
        for (int k = 0; k < 3; ++k)
            s[rng() % s.size()] = static_cast<char>(rng() % 128);
        if (auto r = parseRequest(s)) {
            if (r->kind == Request::Kind::Drop || r->kind == Request::Kind::DragOutEnd) {
                EXPECT_TRUE(validTransferId(r->transfer));
            }
        }
        if (auto m = parseAgentMessage(s)) {
            if (auto* d = std::get_if<DragSource>(&*m)) {
                EXPECT_TRUE(validTransferId(d->transfer));
            }
        }
    }
}
