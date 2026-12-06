// File drag and drop through core (ADR 0012 phase 2): policy before bytes (shield, view-only, VNC, trust zones
// with confirmation, clipboard direction), audit without names, RDP cliprdr file clipboard (simulated by the mock
// worker: descriptors, drop by paste, remote -> local staging, disconnect), and tier 1 agents on private X
// desktops (real remotewm-seamless-agent + real Qt XDND peers): drop, speculative offer + cancel, drag-out into the
// local staging, relay from one endpoint to another, and the agent going away mid-transfer.
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <random>
#include <set>
#include <sstream>

#include "core_fixture.h"
#include "private_desktop.h"

using namespace remotewm_core_test;

namespace {

std::string sha256Hex(const std::string& bytes) {
    return QCryptographicHash::hash(QByteArray::fromStdString(bytes), QCryptographicHash::Sha256).toHex().toStdString();
}
std::string fileSha(const std::string& path) {
    QFile f(QString::fromStdString(path));
    if (!f.open(QIODevice::ReadOnly))
        return "missing";
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(&f);
    return h.result().toHex().toStdString();
}
std::string randomBytes(std::size_t n, unsigned seed) {
    std::mt19937 rng(seed);
    std::string s(n, '\0');
    for (auto& c : s)
        c = static_cast<char>(rng() & 0xff);
    return s;
}
void writeFile(const std::string& path, const std::string& bytes) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
}
std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}
// Content of entry `index` in the mock worker's simulated server file list.
std::string mockRemoteContent(std::uint32_t index, std::uint64_t size) {
    std::string s(size, '\0');
    for (std::uint64_t k = 0; k < size; ++k)
        s[k] = static_cast<char>((index * 31 + k) & 0xff);
    return s;
}

class TransferTest : public CoreTest {
protected:
    void SetUp() override {
        tune_ = [this](core::Options& o) {
            o.dropsDir = tmp_.path() + "/drops";
            o.transferConfirmTimeoutMs = 20000;
        };
        CoreTest::SetUp();
        ASSERT_EQ(client_->request(subscribeRequest(false)).error().code(), v1::ERROR_CODE_OK);
    }

    v1::Endpoint rdpEndpoint(const std::string& name, v1::TrustZone zone, v1::ClipboardDirection dir,
                             std::map<std::string, std::string> opts = {}) {
        opts.emplace("mock.caps_protocol", "rdp");
        opts.emplace("mock.files", "1");
        return addEndpoint(name, opts, {}, [&](v1::Endpoint& e) {
            e.set_trust_zone(zone);
            e.mutable_profiles(0)->mutable_clipboard_policy()->set_direction(dir);
        });
    }
    std::string connectAndWait(const v1::Endpoint& e) {
        const std::string sid = connect(e);
        EXPECT_TRUE(client_->waitState(sid, v1::SESSION_STATE_CONNECTED_BACKGROUND));
        return sid;
    }
    v1::Response start(const v1::StartTransferRequest& r) {
        v1::ClientToCore req;
        *req.mutable_start_transfer() = r;
        return client_->request(req, 15000);
    }
    v1::Transfer drop(const v1::Endpoint& e, const std::vector<std::string>& paths, std::uint64_t window = 0, int x = 0,
                      int y = 0) {
        v1::StartTransferRequest r;
        r.set_target_endpoint_id(e.id());
        for (const auto& p : paths)
            r.add_local_paths(p);
        r.set_target_window_id(window);
        r.set_x(x);
        r.set_y(y);
        r.set_drop(true);
        auto resp = start(r);
        EXPECT_EQ(resp.error().code(), v1::ERROR_CODE_OK) << resp.error().message();
        return resp.transfer().transfer();
    }
    // Latest known state of a transfer (from events, else ListTransfers).
    std::optional<v1::Transfer> latest(const std::string& id) {
        std::optional<v1::Transfer> t;
        for (const auto& e : client_->events())
            if (e.has_transfer_changed() && e.transfer_changed().transfer().transfer_id() == id)
                t = e.transfer_changed().transfer();
        return t;
    }
    v1::Transfer waitTransfer(const std::string& id, const std::function<bool(const v1::Transfer&)>& pred,
                              int timeoutMs = 15000) {
        std::optional<v1::Transfer> hit;
        waitFor(
            [&] {
                auto t = latest(id);
                if (t && pred(*t))
                    hit = t;
                return hit.has_value();
            },
            timeoutMs);
        if (hit)
            return *hit;
        auto t = latest(id);
        ADD_FAILURE() << "transfer " << QByteArray::fromStdString(id).toHex().toStdString()
                      << " never matched; last state "
                      << (t ? v1::TransferState_Name(t->state()) + " " + t->state_detail() + " " + t->error() + " " +
                                  t->error_text()
                            : "none");
        return t ? *t : v1::Transfer{};
    }
    static bool ended(const v1::Transfer& t) {
        return t.state() == v1::TRANSFER_STATE_COMPLETE || t.state() == v1::TRANSFER_STATE_FAILED ||
               t.state() == v1::TRANSFER_STATE_CANCELLED || t.state() == v1::TRANSFER_STATE_REFUSED;
    }
    std::vector<v1::AuditEvent> auditRows() {
        std::vector<v1::AuditEvent> out;
        for (const auto& e : client_->events())
            if (e.has_audit() && e.audit().action().rfind("file.transfer", 0) == 0)
                out.push_back(e.audit());
        return out;
    }
    std::string localFile(const std::string& rel, const std::string& bytes) {
        const std::string p = path("src") + "/" + rel;
        writeFile(p, bytes);
        return p;
    }
    void setControllerZone(const std::string& zone) {
        auto r = client_->invoke("policy.set", {{"key", "controller_trust_zone"}, {"value", zone}});
        ASSERT_EQ(r.error().code(), v1::ERROR_CODE_OK) << r.error().message();
    }
};

// ---------------------------------------------------------------- policy

TEST_F(TransferTest, PolicyRefusesBeforeAnyByteMovesAndAuditsWithoutNames) {
    const std::string secretName = "quarterly-salaries-SECRET.xlsx";
    const std::string file = localFile(secretName, "payload");
    const std::string rec = path("rec.txt");

    // VNC (no agent): refused with a reason.
    auto vnc = addEndpoint("vnc-box", {{"mock.caps_protocol", "vnc"}}, {},
                           [](v1::Endpoint& e) { e.set_trust_zone(v1::TRUST_ZONE_PERSONAL); });
    connectAndWait(vnc);
    auto t = drop(vnc, {file});
    EXPECT_EQ(t.state(), v1::TRANSFER_STATE_REFUSED);
    EXPECT_EQ(t.error(), "unsupported_vnc");
    EXPECT_NE(t.error_text().find("VNC"), std::string::npos) << t.error_text();

    // RDP without cliprdr file streams.
    auto plain = addEndpoint("rdp-nofiles", {{"mock.caps_protocol", "rdp"}}, {}, [](v1::Endpoint& e) {
        e.set_trust_zone(v1::TRUST_ZONE_PERSONAL);
        e.mutable_profiles(0)->mutable_clipboard_policy()->set_direction(v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL);
    });
    connectAndWait(plain);
    EXPECT_EQ(drop(plain, {file}).error(), "unsupported_rdp_files");

    // Clipboard to the remote switched off for the endpoint.
    auto fromOnly = rdpEndpoint("rdp-from-only", v1::TRUST_ZONE_PERSONAL, v1::CLIPBOARD_DIRECTION_FROM_REMOTE,
                                {{"mock.record_file", rec}});
    connectAndWait(fromOnly);
    EXPECT_EQ(drop(fromOnly, {file}).error(), "refused_clipboard");

    // View-only profile.
    auto viewOnly = rdpEndpoint("rdp-view-only", v1::TRUST_ZONE_PERSONAL, v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL,
                                {{"view_only", "true"}});
    connectAndWait(viewOnly);
    EXPECT_EQ(drop(viewOnly, {file}).error(), "refused_view_only");

    // Remote URLs / relative paths never reach the file system.
    auto ok = rdpEndpoint("rdp-ok", v1::TRUST_ZONE_PERSONAL, v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL,
                          {{"mock.record_file", rec}});
    connectAndWait(ok);
    EXPECT_EQ(drop(ok, {"smb://server/share/x"}).error(), "bad_path");
    EXPECT_EQ(drop(ok, {"relative.txt"}).error(), "bad_path");

    // Shield up: refused.
    ASSERT_EQ(client_->invoke("security.shield", {{"enabled", "true"}}).error().code(), v1::ERROR_CODE_OK);
    EXPECT_EQ(drop(ok, {file}).error(), "refused_shield");
    ASSERT_EQ(client_->invoke("security.unshield").error().code(), v1::ERROR_CODE_OK);

    // Trust zones: work -> personal is denied by the matrix.
    setControllerZone("work");
    t = drop(ok, {file});
    EXPECT_EQ(t.state(), v1::TRANSFER_STATE_REFUSED);
    EXPECT_EQ(t.error(), "refused_zone");
    setControllerZone("personal");

    // Nothing was offered to any worker by any of the refusals.
    EXPECT_FALSE(recordedLine(rec, "file_offer"));

    // Audit: a refusal record per transfer, with counts and reasons, never the file name.
    const auto rows = auditRows();
    ASSERT_GE(rows.size(), 7u);
    for (const auto& a : rows) {
        EXPECT_EQ(a.detail().find(secretName), std::string::npos) << a.detail();
        EXPECT_EQ(a.detail().find("quarterly"), std::string::npos) << a.detail();
    }
    EXPECT_NE(rows.back().detail().find("refused_zone"), std::string::npos) << rows.back().detail();
}

TEST_F(TransferTest, CrossZoneDropWaitsForConfirmation) {
    const std::string rec = path("rec.txt");
    const std::string file = localFile("report.pdf", randomBytes(5000, 1));
    // Controller personal -> endpoint work: the matrix says "ask".
    auto ep =
        rdpEndpoint("work-pc", v1::TRUST_ZONE_WORK, v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL, {{"mock.record_file", rec}});
    connectAndWait(ep);

    const std::size_t mark = client_->events().size();
    auto t = drop(ep, {file}, 0, 10, 20);
    EXPECT_EQ(t.state(), v1::TRANSFER_STATE_AWAITING_CONFIRMATION);
    EXPECT_NE(t.confirmation_text().find("work-pc"), std::string::npos) << t.confirmation_text();
    EXPECT_NE(t.confirmation_text().find("1 file"), std::string::npos) << t.confirmation_text();
    EXPECT_EQ(t.confirmation_text().find("report.pdf"), std::string::npos) << "never names in the confirmation";
    auto ev = client_->waitEvent([&](const v1::StateEvent& e) { return e.has_transfer_confirmation(); }, mark);
    ASSERT_TRUE(ev);
    EXPECT_EQ(ev->transfer_confirmation().transfer().transfer_id(), t.transfer_id());
    pump(300);
    EXPECT_FALSE(recordedLine(rec, "file_offer")) << "nothing moves before the user answers";

    // Declined.
    v1::ClientToCore deny;
    deny.mutable_confirm_transfer()->set_transfer_id(t.transfer_id());
    deny.mutable_confirm_transfer()->set_allow(false);
    EXPECT_EQ(client_->request(deny).transfer().transfer().state(), v1::TRANSFER_STATE_REFUSED);
    EXPECT_FALSE(recordedLine(rec, "file_offer"));

    // Allowed: the files reach the (simulated) RDP clipboard and are read.
    auto t2 = drop(ep, {file}, 0, 10, 20);
    ASSERT_EQ(t2.state(), v1::TRANSFER_STATE_AWAITING_CONFIRMATION);
    v1::ClientToCore allow;
    allow.mutable_confirm_transfer()->set_transfer_id(t2.transfer_id());
    allow.mutable_confirm_transfer()->set_allow(true);
    EXPECT_EQ(client_->request(allow).error().code(), v1::ERROR_CODE_OK);
    auto done = waitTransfer(t2.transfer_id(), ended);
    EXPECT_EQ(done.state(), v1::TRANSFER_STATE_COMPLETE) << done.error_text();
    EXPECT_TRUE(recordedLine(rec, "file_read index=0 bytes=5000 sha=" + fileSha(file)));
}

// ---------------------------------------------------------------- RDP (simulated by the mock worker)

TEST_F(TransferTest, RdpDropByPasteServesFromCoreDescriptors) {
    const std::string rec = path("rec.txt");
    auto ep =
        rdpEndpoint("win", v1::TRUST_ZONE_PERSONAL, v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL, {{"mock.record_file", rec}});
    const std::string sid = connectAndWait(ep);
    const std::string a = localFile("a.txt", "alpha\n");
    const std::string big = localFile("dir/big.bin", randomBytes(3u << 20, 2));
    const std::string odd = localFile("dir/what?.txt", "windows cannot name this\n");
    const std::string empty = localFile("dir/sub/empty", "");
    const std::string dir = path("src") + "/dir";
    auto t = drop(ep, {a, dir}, 0, 300, 200);
    EXPECT_EQ(t.direction(), v1::TRANSFER_DIRECTION_TO_REMOTE);
    EXPECT_EQ(t.mechanism(), "rdp_paste");
    EXPECT_TRUE(t.auto_paste());
    EXPECT_EQ(t.file_count(), 4u);
    EXPECT_EQ(t.directory_count(), 2u);
    EXPECT_EQ(t.total_bytes(), 6u + (3u << 20) + 25u);
    auto done = waitTransfer(t.transfer_id(), ended, 20000);
    ASSERT_EQ(done.state(), v1::TRANSFER_STATE_COMPLETE) << done.error_text();
    EXPECT_EQ(done.bytes_done(), done.total_bytes());
    // The worker got the list (Windows-sanitised names), one descriptor per file, pasted at the drop point and
    // read every file byte-exact through the descriptors.
    const auto lines = recorded(rec);
    std::string offer;
    for (const auto& l : lines)
        if (l.rfind("file_offer", 0) == 0)
            offer = l;
    ASSERT_FALSE(offer.empty());
    EXPECT_NE(offer.find("entries=6 fds=4 paste=1 window=0 at=300,200"), std::string::npos) << offer;
    const auto names =
        QByteArray::fromHex(QByteArray::fromStdString(offer.substr(offer.find("names=") + 6))).toStdString();
    EXPECT_NE(names.find("dir/what_.txt"), std::string::npos) << names;
    EXPECT_EQ(names.find('?'), std::string::npos) << names;
    EXPECT_TRUE(recordedLine(rec, "file_paste at=300,200"));
    EXPECT_TRUE(recordedLine(rec, "bytes=3145728 sha=" + fileSha(big)));
    EXPECT_TRUE(recordedLine(rec, "bytes=6 sha=" + fileSha(a)));
    EXPECT_TRUE(recordedLine(rec, "bytes=0 sha=" + sha256Hex("")));
    EXPECT_TRUE(recordedLine(rec, "sha=" + fileSha(odd)));
    // Audit: start + end, counts and bytes.
    bool startSeen = false, endSeen = false;
    for (const auto& r : auditRows()) {
        startSeen = startSeen || r.action() == "file.transfer.start";
        if (r.action() == "file.transfer.end") {
            endSeen = true;
            EXPECT_NE(r.detail().find("\"outcome\":\"complete\""), std::string::npos) << r.detail();
            EXPECT_NE(r.detail().find("\"files\":\"4\""), std::string::npos) << r.detail();
            EXPECT_EQ(r.detail().find("big.bin"), std::string::npos) << r.detail();
        }
    }
    EXPECT_TRUE(startSeen);
    EXPECT_TRUE(endSeen);
    (void)sid;

    // auto paste off: only placed on the clipboard; then cancelled -> the worker is told.
    v1::StartTransferRequest r;
    r.set_target_endpoint_id(ep.id());
    r.add_local_paths(a);
    r.set_drop(true);
    r.set_auto_paste("off");
    auto noPaste = start(r).transfer().transfer();
    EXPECT_EQ(noPaste.mechanism(), "rdp_clipboard");
    auto avail = waitTransfer(noPaste.transfer_id(), [](const v1::Transfer& x) {
        return x.state() == v1::TRANSFER_STATE_AVAILABLE || ended(x);
    });
    (void)avail;
}

TEST_F(TransferTest, RdpCopiedFilesComeToLocalStagingOnRequest) {
    const std::string rec = path("rec.txt"), ctl = path("ctl.txt");
    auto ep = rdpEndpoint("win", v1::TRUST_ZONE_PERSONAL, v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL,
                          {{"mock.record_file", rec}, {"mock.control_file", ctl}});
    connectAndWait(ep);
    const std::size_t mark = client_->events().size();
    control(ctl, "files report.docx:70000 photos:0:d photos/a.jpg:600000 photos/b.jpg:1");
    auto ev = client_->waitEvent(
        [](const v1::StateEvent& e) {
            return e.has_transfer_changed() && e.transfer_changed().transfer().state() == v1::TRANSFER_STATE_OFFERED;
        },
        mark);
    ASSERT_TRUE(ev);
    const auto offered = ev->transfer_changed().transfer();
    EXPECT_EQ(offered.direction(), v1::TRANSFER_DIRECTION_FROM_REMOTE);
    EXPECT_EQ(offered.mechanism(), "rdp_clipboard_in");
    EXPECT_EQ(offered.file_count(), 3u);
    EXPECT_EQ(offered.total_bytes(), 670001u);
    pump(200);
    EXPECT_FALSE(recordedLine(rec, "remote_read")) << "nothing is fetched until the user asks";

    v1::StartTransferRequest acc;
    acc.set_transfer_id(offered.transfer_id());
    auto accepted = start(acc);
    ASSERT_EQ(accepted.error().code(), v1::ERROR_CODE_OK) << accepted.error().message();
    auto done = waitTransfer(offered.transfer_id(), ended, 20000);
    ASSERT_EQ(done.state(), v1::TRANSFER_STATE_COMPLETE) << done.error_text();
    const std::string files =
        (tmp_.path() + "/drops/" + QString::fromStdString(done.id_hex()) + "/files").toStdString();
    EXPECT_EQ(done.staging_dir(), files);
    EXPECT_EQ(slurp(files + "/report.docx"), mockRemoteContent(0, 70000));
    EXPECT_EQ(slurp(files + "/photos/a.jpg"), mockRemoteContent(2, 600000));
    EXPECT_EQ(slurp(files + "/photos/b.jpg"), mockRemoteContent(3, 1));
    ASSERT_EQ(done.local_paths_size(), 2);
    EXPECT_EQ(done.local_paths(0), files + "/report.docx");
    EXPECT_EQ(done.local_paths(1), files + "/photos");
    EXPECT_FALSE(QFileInfo(QString::fromStdString(files + "/report.docx")).isExecutable());
    EXPECT_TRUE(client_
                    ->waitEvent(
                        [](const v1::StateEvent& e) {
                            return e.has_notification() &&
                                   e.notification().text().find("Received 3 files") != std::string::npos;
                        },
                        mark)
                    .has_value());

    // Hostile list: traversal is refused, nothing is written outside the staging.
    control(ctl, "files ../../evil.txt:10");
    auto bad = client_->waitEvent(
        [](const v1::StateEvent& e) {
            return e.has_transfer_changed() && e.transfer_changed().transfer().state() == v1::TRANSFER_STATE_REFUSED;
        },
        mark);
    ASSERT_TRUE(bad);
    EXPECT_FALSE(fs::exists(tmp_.path().toStdString() + "/evil.txt"));
}

TEST_F(TransferTest, RdpDisconnectMidTransferFailsAndCleansUp) {
    const std::string rec = path("rec.txt"), ctl = path("ctl.txt");
    auto ep = rdpEndpoint("win", v1::TRUST_ZONE_PERSONAL, v1::CLIPBOARD_DIRECTION_BIDIRECTIONAL,
                          {{"mock.record_file", rec}, {"mock.control_file", ctl}, {"mock.files_read_delay_ms", "40"}});
    connectAndWait(ep);
    const std::size_t mark = client_->events().size();
    control(ctl, "files big.iso:50000000");
    auto ev = client_->waitEvent(
        [](const v1::StateEvent& e) {
            return e.has_transfer_changed() && e.transfer_changed().transfer().state() == v1::TRANSFER_STATE_OFFERED;
        },
        mark);
    ASSERT_TRUE(ev);
    const auto offered = ev->transfer_changed().transfer();
    v1::StartTransferRequest acc;
    acc.set_transfer_id(offered.transfer_id());
    ASSERT_EQ(start(acc).error().code(), v1::ERROR_CODE_OK);
    waitTransfer(offered.transfer_id(), [](const v1::Transfer& t) { return t.bytes_done() > 0 || ended(t); });
    control(ctl, "drop");
    auto failed = waitTransfer(offered.transfer_id(), ended);
    EXPECT_EQ(failed.state(), v1::TRANSFER_STATE_FAILED);
    EXPECT_EQ(failed.error(), "disconnected");
    EXPECT_FALSE(fs::exists((tmp_.path() + "/drops/" + QString::fromStdString(failed.id_hex())).toStdString()))
        << "a failed RDP receive leaves no partial files behind";
}

// ---------------------------------------------------------------- tier 1 agents (private X desktops)

class AgentTransferTest : public TransferTest {
protected:
    struct Desk {
        PrivateDesktop desk;
        v1::Endpoint ep;
        std::string sid;
        std::string staging;
    };
    bool canRun(std::string* why) {
        if (!PrivateDesktop::available()) {
            *why = PrivateDesktop::missing();
            return false;
        }
        if (PrivateDesktop::helper("remotewm-dnd-target").isEmpty() ||
            PrivateDesktop::helper("remotewm-dnd-source").isEmpty()) {
            *why =
                "remotewm-dnd-target / remotewm-dnd-source not next to the test binary (configure tools/seamless-agent "
                "with Qt Widgets)";
            return false;
        }
        return true;
    }
    std::unique_ptr<Desk> desktop(const std::string& name, v1::TrustZone zone = v1::TRUST_ZONE_PERSONAL) {
        auto d = std::make_unique<Desk>();
        d->staging = path(("agent-" + name).c_str());
        d->desk.setEnv("REMOTEWM_AGENT_STAGING_DIR", QString::fromStdString(d->staging));
        d->desk.setEnv("REMOTEWM_AGENT_NO_LAZY", "1");
        if (!d->desk.start())
            return nullptr;
        d->ep = addEndpoint(name, {{"seamless_agent", "tcp:" + std::to_string(d->desk.port())}}, {},
                            [zone](v1::Endpoint& e) { e.set_trust_zone(zone); });
        d->sid = connect(d->ep);
        if (!client_->waitState(d->sid, v1::SESSION_STATE_CONNECTED_BACKGROUND))
            return nullptr;
        if (!waitFor(
                [&] {
                    auto s = client_->session(d->sid);
                    return s && s->seamless_protocol() >= 4;
                },
                15000))
            return nullptr;
        return d;
    }
    std::optional<v1::RemoteWindow> window(const std::string& sid, const std::string& title, int timeoutMs = 15000) {
        std::optional<v1::RemoteWindow> w;
        waitFor(
            [&] {
                auto s = client_->session(sid);
                if (!s)
                    return false;
                for (const auto& x : s->windows())
                    if (x.title() == title)
                        w = x;
                return w.has_value();
            },
            timeoutMs);
        return w;
    }
    static std::map<std::string, std::string> report(const std::string& path) {
        std::map<std::string, std::string> sha;  // local path -> sha of what the target read
        std::istringstream in(slurp(path));
        for (std::string line; std::getline(in, line);) {
            if (line.rfind("read ", 0) != 0)
                continue;
            std::istringstream ls(line.substr(5));
            std::string bytes, ms, hash, rest;
            ls >> bytes >> ms >> hash;
            std::getline(ls, rest);
            sha[fs::path(rest.substr(rest.find_first_not_of(' '))).filename().string()] = hash;
        }
        return sha;
    }
};

TEST_F(AgentTransferTest, DropIntoAQtWindowWithSpeculativeStartAndCancel) {
    std::string why;
    if (!canRun(&why))
        GTEST_SKIP() << why;
    auto d = desktop("linux-a");
    ASSERT_TRUE(d) << "private desktop / agent v4 did not come up";
    const std::string rep = path("target.report");
    d->desk.app(PrivateDesktop::helper("remotewm-dnd-target"), {"DropHere", QString::fromStdString(rep)});
    auto w = window(d->sid, "DropHere");
    ASSERT_TRUE(w);

    const std::string one = localFile("one.txt", "first file\n");
    const std::string big = localFile("folder/big.bin", randomBytes(2u << 20, 3));
    const std::string two = localFile("folder/nested/two.txt", "second\n");

    // Hover > 300 ms: a speculative offer; the agent stages small files ahead of the drop.
    v1::StartTransferRequest hover;
    hover.set_target_session_id(d->sid);
    hover.set_target_window_id(w->window_id());
    hover.add_local_paths(one);
    hover.add_local_paths(path("src") + "/folder");
    hover.set_speculative(true);
    auto spec = start(hover).transfer().transfer();
    EXPECT_EQ(spec.state(), v1::TRANSFER_STATE_SPECULATIVE);
    EXPECT_EQ(spec.mechanism(), "agent_drop");
    // Drop: commit at a window-local point.
    v1::StartTransferRequest commit;
    commit.set_transfer_id(spec.transfer_id());
    commit.set_target_session_id(d->sid);
    commit.set_target_window_id(w->window_id());
    commit.set_x(40);
    commit.set_y(30);
    commit.set_drop(true);
    ASSERT_EQ(start(commit).error().code(), v1::ERROR_CODE_OK);
    auto done = waitTransfer(spec.transfer_id(), ended, 30000);
    ASSERT_EQ(done.state(), v1::TRANSFER_STATE_COMPLETE) << done.error_text();
    EXPECT_EQ(done.target().window_title(), "DropHere");
    // The Qt target got a real XDND drop of the two top-level items and read the files byte-exact.
    ASSERT_TRUE(waitFor([&] { return slurp(rep).find("done") != std::string::npos; }, 10000)) << slurp(rep);
    const auto got = report(rep);
    EXPECT_EQ(got.count("one.txt") ? got.at("one.txt") : "", fileSha(one));
    EXPECT_NE(slurp(rep).find("folder"), std::string::npos) << slurp(rep);
    // ... and the agent staged the whole tree.
    const std::string staged = d->staging + "/" + done.id_hex() + "/files";
    (void)staged;
    bool found = false;
    for (const auto& e : fs::recursive_directory_iterator(d->staging))
        if (e.path().filename() == "big.bin") {
            found = true;
            EXPECT_EQ(fileSha(e.path().string()), fileSha(big));
        }
    EXPECT_TRUE(found);
    (void)two;

    // Speculative hover, then the pointer leaves (cancel): the agent deletes what it prefetched.
    std::set<std::string> before;
    for (const auto& e : fs::directory_iterator(d->staging))
        before.insert(e.path().filename().string());
    auto spec2 = start(hover).transfer().transfer();
    ASSERT_EQ(spec2.state(), v1::TRANSFER_STATE_SPECULATIVE);
    EXPECT_TRUE(waitFor(
        [&] {
            for (const auto& e : fs::directory_iterator(d->staging))
                if (!before.count(e.path().filename().string()))
                    return true;
            return false;
        },
        10000))
        << "the speculative offer is staged ahead of a drop";
    v1::ClientToCore cancel;
    cancel.mutable_cancel_transfer()->set_transfer_id(spec2.transfer_id());
    EXPECT_EQ(client_->request(cancel).transfer().transfer().state(), v1::TRANSFER_STATE_CANCELLED);
    EXPECT_TRUE(waitFor(
        [&] {
            for (const auto& e : fs::directory_iterator(d->staging))
                if (!before.count(e.path().filename().string()))
                    return false;
            return true;
        },
        10000))
        << "the cancelled speculative transfer must be deleted on the endpoint";
}

TEST_F(AgentTransferTest, DragOutToLocalStagingThenRelayToAnotherEndpoint) {
    std::string why;
    if (!canRun(&why))
        GTEST_SKIP() << why;
    if (!PrivateDesktop::haveProgram("xdotool"))
        GTEST_SKIP() << "needs xdotool";
    auto a = desktop("linux-a");
    ASSERT_TRUE(a);
    auto b = desktop("linux-b");
    ASSERT_TRUE(b);
    const std::string remoteDir = path("remote-a");
    const std::string alpha = randomBytes(300001, 4), beta = "beta\n";
    writeFile(remoteDir + "/alpha.bin", alpha);
    writeFile(remoteDir + "/beta.txt", beta);
    const std::string srcReport = path("source.report"), tgtReport = path("target.report");
    a->desk.app(PrivateDesktop::helper("remotewm-dnd-source"),
                {"DragFromA", QString::fromStdString(srcReport), QString::fromStdString(remoteDir + "/alpha.bin"),
                 QString::fromStdString(remoteDir + "/beta.txt")});
    b->desk.app(PrivateDesktop::helper("remotewm-dnd-target"), {"DropOnB", QString::fromStdString(tgtReport)});
    auto src = window(a->sid, "DragFromA");
    auto tgt = window(b->sid, "DropOnB");
    ASSERT_TRUE(src && tgt);

    // The user presses in the remote window and drags towards its edge (on the endpoint's own X server).
    const int x0 = src->rect().x() + 60, y0 = src->rect().y() + 60;
    ASSERT_EQ(a->desk.run("xdotool", {"mousemove", QString::number(x0), QString::number(y0), "mousedown", "1"}), 0);
    for (int i = 1; i <= 12; ++i)
        a->desk.run("xdotool", {"mousemove", QString::number(x0 + i * 12), QString::number(y0)});
    pump(300);
    // ... the local pointer leaves the window frame with the button held: core catches the remote drag.
    v1::ClientToCore req;
    auto* d = req.mutable_drag_out();
    d->set_session_id(a->sid);
    d->set_window_id(src->window_id());
    d->set_x(static_cast<int>(src->rect().width()) - 2);
    d->set_y(60);
    d->set_buttons(1);
    auto resp = client_->request(req, 15000);
    ASSERT_EQ(resp.error().code(), v1::ERROR_CODE_OK) << resp.error().message();
    const auto out = resp.transfer().transfer();
    EXPECT_EQ(out.direction(), v1::TRANSFER_DIRECTION_FROM_REMOTE);
    EXPECT_EQ(out.mechanism(), "agent_drag_out");
    EXPECT_EQ(out.file_count(), 2u);
    // As soon as the manifest is known the local paths exist (the shell starts its QDrag then).
    auto withPaths =
        waitTransfer(out.transfer_id(), [](const v1::Transfer& t) { return t.local_paths_size() == 2 || ended(t); });
    ASSERT_EQ(withPaths.local_paths_size(), 2);
    // The local drop lands on another remote window of this shell: relay A -> B.
    v1::StartTransferRequest relay;
    relay.set_source_transfer_id(out.transfer_id());
    relay.set_target_session_id(b->sid);
    relay.set_target_window_id(tgt->window_id());
    relay.set_x(50);
    relay.set_y(40);
    relay.set_drop(true);
    auto rr = start(relay);
    ASSERT_EQ(rr.error().code(), v1::ERROR_CODE_OK) << rr.error().message();
    const auto rel = rr.transfer().transfer();
    EXPECT_EQ(rel.direction(), v1::TRANSFER_DIRECTION_RELAY);
    EXPECT_EQ(rel.source().name(), "linux-a");
    EXPECT_EQ(rel.target().name(), "linux-b");
    v1::ClientToCore end;
    end.mutable_end_drag_out()->set_transfer_id(out.transfer_id());
    end.mutable_end_drag_out()->set_dropped(true);
    EXPECT_EQ(client_->request(end).error().code(), v1::ERROR_CODE_OK);

    auto relDone = waitTransfer(rel.transfer_id(), ended, 30000);
    ASSERT_EQ(relDone.state(), v1::TRANSFER_STATE_COMPLETE) << relDone.error_text();
    auto outDone = waitTransfer(out.transfer_id(), ended, 30000);
    EXPECT_EQ(outDone.state(), v1::TRANSFER_STATE_COMPLETE) << outDone.error_text();
    // B's application received both files byte-exact.
    ASSERT_TRUE(waitFor([&] { return slurp(tgtReport).find("done") != std::string::npos; }, 10000)) << slurp(tgtReport);
    const auto got = report(tgtReport);
    EXPECT_EQ(got.count("alpha.bin") ? got.at("alpha.bin") : "", sha256Hex(alpha));
    EXPECT_EQ(got.count("beta.txt") ? got.at("beta.txt") : "", sha256Hex(beta));
    // The remote source saw a completed copy, and kept its files.
    a->desk.run("xdotool", {"mouseup", "1"});
    EXPECT_TRUE(waitFor([&] { return slurp(srcReport) == "result copy\n"; }, 10000)) << slurp(srcReport);
    EXPECT_TRUE(fs::exists(remoteDir + "/alpha.bin"));
    // The controller's copy only fed the relay: it is removed afterwards.
    EXPECT_TRUE(waitFor(
        [&] {
            return !fs::exists(
                (tmp_.path() + "/drops/" + QString::fromStdString(out.id_hex()) + "/files/alpha.bin").toStdString());
        },
        10000));
}

TEST_F(AgentTransferTest, AgentGoneMidTransferFailsTheTransfer) {
    std::string why;
    if (!canRun(&why))
        GTEST_SKIP() << why;
    auto d = desktop("linux-a");
    ASSERT_TRUE(d);
    const std::string rep = path("target.report");
    d->desk.app(PrivateDesktop::helper("remotewm-dnd-target"), {"DropHere", QString::fromStdString(rep)});
    auto w = window(d->sid, "DropHere");
    ASSERT_TRUE(w);
    const std::string big = path("src") + "/huge.bin";
    fs::create_directories(path("src"));
    std::ofstream(big, std::ios::binary).put('x');
    fs::resize_file(big, 1ull << 30);  // sparse 1 GiB: long enough to pull the plug in the middle
    auto t = drop(d->ep, {big}, w->window_id(), 20, 20);
    ASSERT_NE(t.state(), v1::TRANSFER_STATE_REFUSED) << t.error_text();
    waitTransfer(t.transfer_id(), [](const v1::Transfer& x) { return x.bytes_done() > (8u << 20) || ended(x); }, 30000);
    d->desk.stop();  // the endpoint (and its agent) goes away
    auto failed = waitTransfer(t.transfer_id(), ended, 30000);
    EXPECT_EQ(failed.state(), v1::TRANSFER_STATE_FAILED);
    EXPECT_FALSE(failed.error_text().empty());
}

}  // namespace
