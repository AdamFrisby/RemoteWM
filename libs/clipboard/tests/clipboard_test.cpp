#include <gtest/gtest.h>

#include "remotewm/clipboard/broker.h"

using namespace remotewm;
using namespace remotewm::clipboard;
using namespace std::chrono_literals;
using namespace std::string_view_literals;

namespace {
struct Ep {
    EndpointId id = EndpointId::generate();
    SessionId session = SessionId::generate();
    TrustZone zone;
    explicit Ep(TrustZone z) : zone(z) {}
    OfferAnnouncement text(std::string_view t, bool sensitive = false) const {
        OfferAnnouncement a{id, session, zone, {ClipboardFormat::PlainText}, t.size(), sensitive, t};
        return a;
    }
    OfferAnnouncement lazy(std::uint64_t size) const {
        return OfferAnnouncement{id, session, zone, {ClipboardFormat::PlainText}, size, false, std::nullopt};
    }
    PasteTarget target() const { return PasteTarget{id, session, zone}; }
};
const TimePoint t0 = TimePoint{} + 1h;
}  // namespace

// ---- trust matrix (§16.3, CLIP-003) ----

TEST(TrustMatrix, Epic27_WorkToPersonalDenied) {
    auto d = evaluateTransfer(TrustZone::Work, TrustZone::Personal, TrustPolicy::secureDefaults());
    EXPECT_EQ(d.verdict, TransferVerdict::Deny);
    EXPECT_TRUE(d.crossesZones);
    EXPECT_FALSE(d.reason.empty());
}

TEST(TrustMatrix, AnythingIntoProductionRequiresApproval) {
    const auto p = TrustPolicy::secureDefaults();
    for (std::size_t i = 0; i < kTrustZoneCount; ++i) {
        auto d = evaluateTransfer(static_cast<TrustZone>(i), TrustZone::Production, p);
        EXPECT_EQ(d.verdict, TransferVerdict::RequireConfirmation) << toString(static_cast<TrustZone>(i));
    }
}

TEST(TrustMatrix, SecureDefaultsTable) {
    using enum TrustZone;
    using enum TransferVerdict;
    const auto p = TrustPolicy::secureDefaults();
    struct Row {
        TrustZone from, to;
        TransferVerdict v;
        bool sanitise;
    };
    const Row rows[] = {
        {Personal, Personal, Allow, false},
        {Personal, Work, RequireConfirmation, false},
        {Work, Work, Allow, false},
        {Work, Personal, Deny, false},
        {Work, Untrusted, Deny, false},
        {Production, Lab, Allow, false},
        {Production, Personal, Deny, false},
        {Lab, Production, RequireConfirmation, false},
        {Untrusted, Personal, RequireConfirmation, true},
        {Untrusted, Work, RequireConfirmation, true},
        {Production, Untrusted, Deny, false},
    };
    for (const auto& r : rows) {
        auto d = evaluateTransfer(r.from, r.to, p);
        EXPECT_EQ(d.verdict, r.v) << toString(r.from) << "->" << toString(r.to);
        EXPECT_EQ(d.sanitise, r.sanitise) << toString(r.from) << "->" << toString(r.to);
    }
}

TEST(TrustMatrix, PolicyIsConfigurable) {
    auto p = TrustPolicy::secureDefaults();
    p.set(TrustZone::Work, TrustZone::Personal, TransferVerdict::RequireConfirmation);
    EXPECT_EQ(evaluateTransfer(TrustZone::Work, TrustZone::Personal, p).verdict, TransferVerdict::RequireConfirmation);
    EXPECT_EQ(evaluateTransfer(TrustZone::Personal, TrustZone::Personal, TrustPolicy::denyAll()).verdict,
              TransferVerdict::Deny);
}

TEST(TrustMatrix, RichFormatsAndFilesUnsupportedInP0) {
    const auto p = TrustPolicy::secureDefaults();
    for (auto f : {ClipboardFormat::Html, ClipboardFormat::Rtf, ClipboardFormat::Image, ClipboardFormat::FileList}) {
        auto d = evaluateTransfer(TrustZone::Personal, TrustZone::Personal, p, f);
        EXPECT_EQ(d.verdict, TransferVerdict::Deny);
        EXPECT_TRUE(d.unsupportedFormat);
    }
}

TEST(TrustMatrix, CLIP005_SizeBounded) {
    auto p = TrustPolicy::secureDefaults();
    p.maxTextBytes = 10;
    EXPECT_EQ(evaluateTransfer(TrustZone::Personal, TrustZone::Personal, p, ClipboardFormat::PlainText, 11).verdict,
              TransferVerdict::Deny);
}

TEST(Sanitise, StripsControlAndBidi) {
    EXPECT_EQ(sanitisePlainText("a\x1b[31mb\r\n\tc\x00"sv.substr(0, 12)), "a[31mb\n\tc");
    EXPECT_EQ(sanitisePlainText("x\xE2\x80\xAEy"), "xy");  // U+202E RLO
    EXPECT_EQ(sanitisePlainText("h\xC3\xA9llo \xFF"), "h\xC3\xA9llo ");
}

// ---- broker ----

TEST(Broker, CLIP001_OfferCarriesOriginAndTimestamp) {
    ClipboardBroker b;
    Ep a(TrustZone::Work);
    auto r = b.announceOffer(a.text("hello"), t0);
    EXPECT_EQ(r.disposition, OfferDisposition::Accepted);
    auto cur = b.current();
    ASSERT_TRUE(cur);
    EXPECT_EQ(cur->origin.endpoint, a.id);
    EXPECT_EQ(cur->origin.session, a.session);
    EXPECT_EQ(cur->origin.zone, TrustZone::Work);
    EXPECT_EQ(cur->origin.timestamp, t0);
    EXPECT_EQ(cur->origin.sizeBytes, 5u);
    EXPECT_GT(cur->origin.sequence, 0u);
}

TEST(Broker, CLIP002_ExplicitPasteOnly_AllowedSameZone) {
    ClipboardBroker b;
    Ep a(TrustZone::Personal), c(TrustZone::Personal);
    b.announceOffer(a.text("hello"), t0);
    auto out = b.requestPaste(0, c.target(), false, t0 + 1s);
    ASSERT_TRUE(out);
    EXPECT_EQ(out->status, PasteStatus::Delivered);
    EXPECT_EQ(out->text.view(), "hello");
    EXPECT_FALSE(out->decision.crossesZones);
}

TEST(Broker, Epic27_WorkToPersonalDeniedEvenWhenConfirmed) {
    ClipboardBroker b;
    Ep work(TrustZone::Work), home(TrustZone::Personal);
    b.announceOffer(work.text("corp secret"), t0);
    auto out = b.requestPaste(0, home.target(), true, t0);
    ASSERT_TRUE(out);
    EXPECT_EQ(out->status, PasteStatus::Denied);
    EXPECT_TRUE(out->text.empty());
    EXPECT_TRUE(out->decision.crossesZones);
    EXPECT_EQ(out->origin.endpoint, work.id);
}

TEST(Broker, ProductionRequiresConfirmation) {
    ClipboardBroker b;
    Ep lab(TrustZone::Lab), prod(TrustZone::Production);
    b.announceOffer(lab.text("rm -rf"), t0);
    auto out = b.requestPaste(0, prod.target(), false, t0);
    ASSERT_TRUE(out);
    EXPECT_EQ(out->status, PasteStatus::NeedsConfirmation);
    EXPECT_TRUE(out->text.empty());
    out = b.requestPaste(0, prod.target(), true, t0);
    ASSERT_TRUE(out);
    EXPECT_EQ(out->status, PasteStatus::Delivered);
    EXPECT_EQ(out->text.view(), "rm -rf");
}

TEST(Broker, UntrustedOriginIsSanitised) {
    ClipboardBroker b;
    Ep u(TrustZone::Untrusted), p(TrustZone::Personal);
    b.announceOffer(u.text("ls\x1b[2J\n"), t0);
    auto out = b.requestPaste(0, p.target(), true, t0);
    ASSERT_TRUE(out);
    EXPECT_EQ(out->status, PasteStatus::Delivered);
    EXPECT_EQ(out->text.view(), "ls[2J\n");
}

TEST(Broker, Epic27_CLIP004_NoLoopBetweenTwoLiveEndpoints_InlineEcho) {
    ClipboardBroker b;
    Ep a(TrustZone::Personal), c(TrustZone::Personal);
    auto first = b.announceOffer(a.text("ping"), t0);
    ASSERT_EQ(b.requestPaste(0, c.target(), false, t0 + 1s)->status, PasteStatus::Delivered);
    // C's clipboard now changes and C announces it back: must be suppressed.
    auto echo = b.announceOffer(c.text("ping"), t0 + 2s);
    EXPECT_EQ(echo.disposition, OfferDisposition::SuppressedEcho);
    ASSERT_TRUE(b.current());
    EXPECT_EQ(b.current()->id, first.entry);
    EXPECT_EQ(b.current()->origin.endpoint, a.id);
    EXPECT_EQ(b.history().size(), 1u);
    // Pasting the item back to its origin is a no-op.
    EXPECT_EQ(b.requestPaste(0, a.target(), false, t0 + 3s)->status, PasteStatus::SuppressedSameOrigin);
    // Simulate many rounds: history never grows.
    for (int i = 0; i < 20; ++i) {
        b.requestPaste(0, c.target(), false, t0 + 4s);
        b.announceOffer(c.text("ping"), t0 + 4s);
        b.announceOffer(a.text("ping"), t0 + 4s);
    }
    EXPECT_EQ(b.history().size(), 1u);
    // A genuinely new copy on C is accepted.
    EXPECT_EQ(b.announceOffer(c.text("pong"), t0 + 5s).disposition, OfferDisposition::Accepted);
    EXPECT_EQ(b.current()->origin.endpoint, c.id);
}

TEST(Broker, CLIP004_LazyEchoDetectedWhenContentArrives) {
    ClipboardBroker b;
    Ep a(TrustZone::Personal), c(TrustZone::Personal);
    auto first = b.announceOffer(a.lazy(4), t0);
    EXPECT_TRUE(first.needsContentFetch);
    EXPECT_EQ(b.requestPaste(0, c.target(), false, t0)->status, PasteStatus::ContentNotFetched);
    ASSERT_EQ(*b.provideContent(first.entry, "ping", t0), OfferDisposition::Accepted);
    ASSERT_EQ(b.requestPaste(0, c.target(), false, t0)->status, PasteStatus::Delivered);
    auto echo = b.announceOffer(c.lazy(4), t0 + 1s);
    EXPECT_EQ(echo.disposition, OfferDisposition::Accepted);  // unknown until fetched
    EXPECT_EQ(*b.provideContent(echo.entry, "ping", t0 + 1s), OfferDisposition::SuppressedEcho);
    EXPECT_EQ(b.history().size(), 1u);
    EXPECT_EQ(b.current()->origin.endpoint, a.id);
}

TEST(Broker, DuplicateReannouncementDebounced) {
    ClipboardBroker b;
    Ep a(TrustZone::Personal);
    auto r1 = b.announceOffer(a.text("same"), t0);
    auto r2 = b.announceOffer(a.text("same"), t0 + 1ms);
    EXPECT_EQ(r2.disposition, OfferDisposition::SuppressedDuplicate);
    EXPECT_EQ(r2.entry, r1.entry);
    EXPECT_EQ(b.history().size(), 1u);
}

TEST(Broker, CLIP005_OversizeRejectedAndHistoryBounded) {
    BrokerConfig cfg;
    cfg.policy.maxTextBytes = 8;
    cfg.maxHistoryEntries = 3;
    cfg.maxHistoryBytes = 12;
    ClipboardBroker b(cfg);
    Ep a(TrustZone::Personal);
    EXPECT_EQ(b.announceOffer(a.text("123456789"), t0).disposition, OfferDisposition::RejectedTooLarge);
    EXPECT_EQ(b.announceOffer(a.lazy(9), t0).disposition, OfferDisposition::RejectedTooLarge);
    auto lazy = b.announceOffer(a.lazy(2), t0);
    EXPECT_EQ(*b.provideContent(lazy.entry, "123456789", t0), OfferDisposition::RejectedTooLarge);  // lied about size
    EXPECT_TRUE(b.history().empty());
    for (int i = 0; i < 10; ++i)
        b.announceOffer(a.text("item" + std::to_string(i)), t0);
    EXPECT_LE(b.history().size(), 3u);
    EXPECT_LE(b.historyBytes(), 12u);
    EXPECT_EQ(b.requestPaste(0, Ep(TrustZone::Personal).target(), false, t0)->text.view(), "item9");
}

TEST(Broker, HistoryClearedOnDemandAndOnControllerLock) {
    ClipboardBroker b;
    Ep a(TrustZone::Personal), c(TrustZone::Personal);
    b.announceOffer(a.text("one"), t0);
    b.announceOffer(a.text("two"), t0);
    EXPECT_EQ(b.clearAll(t0), 2u);
    EXPECT_TRUE(b.history().empty());
    EXPECT_EQ(b.historyBytes(), 0u);
    EXPECT_FALSE(b.requestPaste(0, c.target(), false, t0));
    b.announceOffer(a.text("three"), t0);
    EXPECT_EQ(b.onControllerLocked(t0), 1u);
    EXPECT_FALSE(b.current());
    EXPECT_EQ(b.requestPaste(0, c.target(), false, t0).error().code, ErrorCode::NotFound);
}

TEST(Broker, LockPolicySensitiveOnly) {
    BrokerConfig cfg;
    cfg.clearOnControllerLock = false;
    ClipboardBroker b(cfg);
    Ep a(TrustZone::Personal);
    b.announceOffer(a.text("plain"), t0);
    b.announceOffer(a.text("hunter2", true), t0);
    EXPECT_EQ(b.onControllerLocked(t0), 1u);
    ASSERT_EQ(b.history().size(), 1u);
    EXPECT_FALSE(b.history()[0].origin.sensitive);
}

TEST(Broker, SensitiveEntriesExpireQuickly) {
    ClipboardBroker b;
    Ep a(TrustZone::Personal);
    b.announceOffer(a.text("plain"), t0);
    b.announceOffer(a.text("hunter2", true), t0);
    b.expire(t0 + 61s);
    ASSERT_EQ(b.history().size(), 1u);
    b.expire(t0 + 31min);
    EXPECT_TRUE(b.history().empty());
}

TEST(Broker, SecureTextWipes) {
    SecureText s("secret-value");
    s.wipe();
    EXPECT_TRUE(s.empty());
    SecureText a("abc"), m(std::move(a));
    EXPECT_TRUE(a.empty());  // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(m.view(), "abc");
}

TEST(Broker, RichAndFileOffersUnsupported) {
    ClipboardBroker b;
    Ep a(TrustZone::Personal), c(TrustZone::Personal);
    OfferAnnouncement files{a.id, a.session, a.zone, {ClipboardFormat::FileList, ClipboardFormat::Image},
                            100,  false,     {}};
    auto r = b.announceOffer(files, t0);
    EXPECT_EQ(r.disposition, OfferDisposition::AcceptedNoText);
    EXPECT_FALSE(r.needsContentFetch);
    EXPECT_EQ(b.requestPaste(0, c.target(), true, t0)->status, PasteStatus::Unsupported);
    EXPECT_EQ(b.provideContent(r.entry, "x", t0).error().code, ErrorCode::Unsupported);
    b.announceOffer(a.text("text"), t0);
    auto html = b.requestPaste(0, c.target(), true, t0, ClipboardFormat::Html);
    EXPECT_EQ(html->status, PasteStatus::Unsupported);
    EXPECT_TRUE(html->decision.unsupportedFormat);
}

TEST(Broker, Epic27_CLIP006_NoContentInAuditOrDiagnostics) {
    ClipboardBroker b;
    Ep work(TrustZone::Work), home(TrustZone::Personal), w2(TrustZone::Work);
    const std::string secret = "S3CR3T-CLIPBOARD-PAYLOAD-XYZZY";
    b.announceOffer(work.text(secret), t0);
    b.requestPaste(0, home.target(), true, t0);  // denied
    b.requestPaste(0, w2.target(), false, t0);   // delivered
    b.announceOffer(w2.text(secret), t0);        // echo
    b.clearAll(t0);
    ASSERT_GE(b.audit().size(), 5u);
    const std::string diag = b.diagnosticsJson();
    EXPECT_EQ(diag.find(secret), std::string::npos);
    EXPECT_EQ(diag.find("XYZZY"), std::string::npos);
    for (const auto& r : b.audit()) {
        EXPECT_EQ(r.toJson().find("XYZZY"), std::string::npos);
        EXPECT_EQ(r.outcome.find("XYZZY"), std::string::npos);
    }
    EXPECT_NE(diag.find("\"action\":\"paste\""), std::string::npos);
    EXPECT_NE(diag.find("\"outcome\":\"denied\""), std::string::npos);
    EXPECT_NE(diag.find(work.id.toString()), std::string::npos);
}
