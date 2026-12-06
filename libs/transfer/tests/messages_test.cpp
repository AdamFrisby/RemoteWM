#include "remotewm/transfer/messages.h"

#include <gtest/gtest.h>

#include <random>

using namespace remotewm;
using namespace remotewm::transfer;

namespace {
std::vector<Message> samples() {
    const TransferId id = TransferId::random();
    Manifest m;
    m.entries = {Entry{1, "dir", EntryKind::Directory, 0, 1700000000123456789},
                 Entry{2, "dir/\xC3\xA9t\xC3\xA9.txt", EntryKind::File, 12345, -5},
                 Entry{7, "big.bin", EntryKind::File, 19ull << 30, 0}};
    Data d{id, 9, 2, 4096, 0, {1, 2, 3, 4, 5}};
    Digest256 sha{};
    sha[0] = 0xab;
    sha[31] = 0xcd;
    return {Offer{id, m, true},
            Offer{id, {}, false},
            Accept{id},
            ReadRequest{id, 3, 2, 99, 65536, Priority::Demand},
            d,
            ReadFailed{id, 4, "source_changed"},
            DigestRequest{id, 2},
            DigestReply{id, 2, sha},
            Complete{id},
            Cancel{id, "cancelled"},
            Pull{id}};
}
}  // namespace

TEST(Messages, RoundTripEveryType) {
    for (const Message& m : samples()) {
        const auto bytes = encode(m);
        auto back = decode(bytes);
        ASSERT_TRUE(back) << typeName(m) << ": " << back.error().message;
        EXPECT_EQ(*back, m) << typeName(m);
        EXPECT_EQ(transferIdOf(*back), transferIdOf(m));
    }
}

TEST(Messages, RejectsTruncatedTrailingAndUnknown) {
    for (const Message& m : samples()) {
        auto bytes = encode(m);
        for (std::size_t cut = 0; cut < bytes.size(); ++cut)
            EXPECT_FALSE(decode(std::span(bytes.data(), cut))) << typeName(m) << " cut at " << cut;
        bytes.push_back(0);
        EXPECT_FALSE(decode(bytes)) << typeName(m) << " with a trailing byte";
    }
    auto bytes = encode(Accept{TransferId::random()});
    bytes[0] = 77;
    EXPECT_FALSE(decode(bytes));
    bytes[0] = 2;
    bytes[1] = 2;  // version
    EXPECT_FALSE(decode(bytes));
    auto nullId = encode(Accept{TransferId{}});
    EXPECT_FALSE(decode(nullId));
}

TEST(Messages, HostileCountsAndSizes) {
    const TransferId id = TransferId::random();
    // An offer that claims 4 billion entries in a tiny message: refused before allocating.
    auto bytes = encode(Offer{id, {}, false});
    bytes[19] = bytes[20] = bytes[21] = bytes[22] = 0xff;
    auto r = decode(bytes);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::ResourceExhausted);
    // Entry count larger than the message can hold.
    bytes = encode(Offer{id, {}, false});
    bytes[19] = 100;
    EXPECT_EQ(decode(bytes).error().code, ErrorCode::ProtocolError);
    // Data payload larger than a read.
    Data big{id, 1, 1, 0, 0, std::vector<std::uint8_t>(Limits{}.maxReadBytes + 1)};
    EXPECT_FALSE(decode(encode(big)));
    // Read of 0 bytes / too many bytes.
    EXPECT_FALSE(decode(encode(ReadRequest{id, 1, 1, 0, 0, Priority::Background})));
    EXPECT_FALSE(decode(encode(ReadRequest{id, 1, 1, 0, Limits{}.maxReadBytes + 1, Priority::Background})));
    // Traversal inside an offer is a protocol error (manifest validation runs in decode).
    Manifest evil;
    evil.entries = {Entry{1, "../../.bashrc", EntryKind::File, 1, 0}};
    EXPECT_EQ(decode(encode(Offer{id, evil, false})).error().code, ErrorCode::ProtocolError);
    Manifest dup;
    dup.entries = {Entry{1, "a", EntryKind::File, 1, 0}, Entry{2, "a", EntryKind::File, 1, 0}};
    EXPECT_FALSE(decode(encode(Offer{id, dup, false})));
    // Reasons are tokens.
    EXPECT_FALSE(decode(encode(Cancel{id, "bad reason with spaces"})));
    EXPECT_FALSE(decode(encode(Cancel{id, ""})));
    EXPECT_FALSE(decode(encode(Cancel{id, std::string(65, 'a')})));
    // Message bigger than the transport cap.
    std::vector<std::uint8_t> huge(maxMessageBytes() + 1, 0);
    EXPECT_EQ(decode(huge).error().code, ErrorCode::ResourceExhausted);
}

TEST(Messages, FuzzDoesNotCrash) {
    std::mt19937 rng(1234);
    const auto valid = samples();
    std::size_t accepted = 0;
    for (int i = 0; i < 20000; ++i) {
        std::vector<std::uint8_t> bytes = encode(valid[static_cast<std::size_t>(i) % valid.size()]);
        const int flips = 1 + static_cast<int>(rng() % 4);
        for (int k = 0; k < flips; ++k)
            bytes[rng() % bytes.size()] = static_cast<std::uint8_t>(rng());
        if (rng() % 3 == 0)
            bytes.resize(rng() % (bytes.size() + 1));
        if (auto r = decode(bytes)) {
            ++accepted;
            if (auto* o = std::get_if<Offer>(&*r)) {
                EXPECT_TRUE(validateManifest(o->manifest));
            }
        }
    }
    for (int i = 0; i < 5000; ++i) {
        std::vector<std::uint8_t> bytes(rng() % 200);
        for (auto& b : bytes)
            b = static_cast<std::uint8_t>(rng());
        if (!bytes.empty())
            bytes[0] = static_cast<std::uint8_t>(1 + rng() % 10);
        if (bytes.size() > 1)
            bytes[1] = 1;
        (void)decode(bytes);
    }
    SUCCEED() << accepted << " mutated messages still decoded";
}
