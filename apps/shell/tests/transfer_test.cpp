// File drag and drop in the shell (ADR 0012): TransferController against the fake backend — what the cursor badge
// says per tier, speculative start and cancel, the drop request (window-local coordinates, commit of a speculative
// transfer), landing markers, the cross-zone confirmation, drag-out into a local QDrag and received files — plus the
// QML pieces rendered offscreen with real rows.
#include <gtest/gtest.h>

#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QMimeData>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QUrl>

#include "fake_backend.h"
#include "transfer_controller.h"

namespace {

void pumpFor(int ms) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
}
bool until(const std::function<bool()>& pred, int ms = 3000) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        if (pred())
            return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    return pred();
}

struct Rig {
    QTemporaryDir dir;
    FakeBackend backend;
    TransferController xfer{&backend};
    QString fileA, fileB, folder;
    Rig() {
        xfer.setDesktopNotifications(false);
        xfer.setSpeculativeDelayMs(30);
        backend.add("forge", 1);  // remotewm_host (agent)
        backend.ep("forge")->tier = "remotewm_host";
        backend.add("win", 2, "windows");
        backend.ep("win")->protocol = "RDP";
        backend.ep("win")->tier = "agentless_rdp_remoteapp";
        backend.add("mac", 3, "macos");
        backend.ep("mac")->tier = "agentless_vnc";
        backend.publish();
        backend.addDesktopWindow("forge:5", "forge", 5, {800, 600}, {{"title", "Mousepad"}});
        backend.addWindow("win:7", "win", 7, QRect(300, 200, 640, 480));  // a RemoteApp window shown as a crop
        backend.addDesktopWindow("mac:1", "mac", 1, {800, 600}, {{"title", "Finder"}});
        fileA = dir.path() + "/report.pdf";
        fileB = dir.path() + "/photo.jpg";
        folder = dir.path() + "/album";
        QDir().mkpath(folder);
        QFile a(fileA);
        EXPECT_TRUE(a.open(QIODevice::WriteOnly)) << qPrintable(fileA);
        a.write(QByteArray(1500, 'a'));
        a.close();
        QFile b(fileB);
        EXPECT_TRUE(b.open(QIODevice::WriteOnly)) << qPrintable(fileB);
        b.write(QByteArray(2500, 'b'));
        b.close();
    }
    QVariantList urls(std::initializer_list<QString> paths) {
        QVariantList out;
        for (const QString& p : paths)
            out.push_back(QUrl::fromLocalFile(p));
        return out;
    }
    static QVariantMap win(const QString& id) { return {{"windowId", id}}; }
};

}  // namespace

TEST(Transfers, BadgeSaysWhatADropWouldDoPerTier) {
    Rig r;
    auto d = r.xfer.dragEnter(Rig::win("forge:5"), r.urls({r.fileA}), {}, 10, 10);
    EXPECT_EQ(d.value("kind").toString(), "drop");
    EXPECT_EQ(d.value("text").toString(), "Drop on forge — Mousepad");
    EXPECT_EQ(d.value("detail").toString(), "report.pdf · 1.5 KB");
    r.xfer.dragLeave();
    d = r.xfer.dragEnter(Rig::win("win:7"), r.urls({r.fileA, r.fileB}), {}, 10, 10);
    EXPECT_EQ(d.value("kind").toString(), "paste");
    EXPECT_EQ(d.value("text").toString(), "Paste into win:7 (RemoteApp)");
    EXPECT_EQ(d.value("detail").toString(), "2 items · 4.0 KB");
    r.xfer.dragLeave();
    d = r.xfer.dragEnter(Rig::win("mac:1"), r.urls({r.fileA}), {}, 10, 10);
    EXPECT_EQ(d.value("kind").toString(), "refuse");
    EXPECT_EQ(d.value("text").toString(), "Not supported: VNC");
    EXPECT_FALSE(r.xfer.drop(Rig::win("mac:1"), r.urls({r.fileA}), 1, 1, 1, 1));
    EXPECT_TRUE(r.backend.transferRequests.isEmpty()) << "a refused drop sends nothing";
    // Remote URLs are refused as a whole; so is everything under the shield.
    d = r.xfer.dragEnter(Rig::win("forge:5"), {QUrl("https://example.com/x.zip"), QUrl::fromLocalFile(r.fileA)}, {}, 10,
                         10);
    EXPECT_EQ(d.value("text").toString(), "Only local files can be dropped");
    r.xfer.dragLeave();
    r.backend.setShield(true);
    d = r.xfer.dragEnter(Rig::win("forge:5"), r.urls({r.fileA}), {}, 10, 10);
    EXPECT_EQ(d.value("text").toString(), "Blocked: the shield is up");
    r.backend.setShield(false);
    r.xfer.dragLeave();
    r.backend.transfersOn = false;
    d = r.xfer.dragEnter(Rig::win("forge:5"), r.urls({r.fileA}), {}, 10, 10);
    EXPECT_EQ(d.value("text").toString(), "File transfer is not available");
}

TEST(Transfers, HoverStartsSpeculativelyLeaveCancelsDropCommits) {
    Rig r;
    // Hover over an agent window: after the delay, a speculative offer; leaving cancels it.
    r.xfer.dragEnter(Rig::win("forge:5"), r.urls({r.fileA}), {}, 100, 100);
    EXPECT_TRUE(r.xfer.hover().value("active").toBool());
    ASSERT_TRUE(until([&] { return r.backend.transferRequests.size() == 1; }));
    EXPECT_TRUE(r.backend.transferRequests[0].toMap().value("speculative").toBool());
    EXPECT_EQ(r.backend.transferRequests[0].toMap().value("windowId").toULongLong(), 5u);
    const QString spec1 = QStringLiteral("%1").arg(1, 32, 16, QLatin1Char('0'));
    r.xfer.dragLeave();
    EXPECT_TRUE(r.backend.log.contains("transfer_cancel:" + spec1));
    EXPECT_FALSE(r.xfer.hover().value("active").toBool());
    // Hover again and drop: the speculative transfer is committed at the window-local point.
    r.xfer.dragEnter(Rig::win("forge:5"), r.urls({r.fileA}), {}, 100, 100);
    ASSERT_TRUE(until([&] { return r.backend.transferRequests.size() == 2; }));
    ASSERT_TRUE(r.xfer.drop(Rig::win("forge:5"), r.urls({r.fileA}), 120, 80, 130, 90));
    ASSERT_EQ(r.backend.transferRequests.size(), 3);
    const QVariantMap commit = r.backend.transferRequests[2].toMap();
    EXPECT_EQ(commit.value("transferId").toString(), QStringLiteral("%1").arg(2, 32, 16, QLatin1Char('0')));
    EXPECT_TRUE(commit.value("drop").toBool());
    EXPECT_EQ(commit.value("x").toInt(), 120);
    EXPECT_EQ(commit.value("y").toInt(), 80);
    EXPECT_FALSE(r.backend.log.contains("transfer_cancel:" + QStringLiteral("%1").arg(2, 32, 16, QLatin1Char('0'))))
        << "a committed speculative transfer is not cancelled when the drag ends";
    // The landing marker sits where the drop happened, in that window.
    const QString id = QStringLiteral("%1").arg(3, 32, 16, QLatin1Char('0'));
    r.backend.setTransfers({QVariantMap{{"id", id},
                                        {"state", "transferring"},
                                        {"files", 1},
                                        {"totalBytes", 1500.0},
                                        {"bytesDone", 300.0},
                                        {"firstName", "report.pdf"},
                                        {"direction", "to_remote"},
                                        {"progress", 0.2},
                                        {"active", true},
                                        {"createdMs", 1.0},
                                        {"stateDetail", "Copying — drops when ready"}}});
    ASSERT_EQ(r.xfer.markers().size(), 1);
    const QVariantMap m = r.xfer.markers()[0].toMap();
    EXPECT_EQ(m.value("windowId").toString(), "forge:5");
    EXPECT_EQ(m.value("mx").toDouble(), 130);
    EXPECT_EQ(m.value("my").toDouble(), 90);
    EXPECT_EQ(m.value("title").toString(), "report.pdf");
    EXPECT_FALSE(m.value("collapsed").toBool());
    EXPECT_EQ(r.xfer.activeCount(), 1);
    // Settled: collapses to a chip, then goes away.
    r.xfer.setMarkerTimings(50, 400);
    QVariantMap row = r.backend.transferList[0].toMap();
    row["state"] = "complete";
    row["active"] = false;
    row["bytesDone"] = 1500.0;
    r.backend.setTransfers({row});
    ASSERT_TRUE(
        until([&] { return !r.xfer.markers().isEmpty() && r.xfer.markers()[0].toMap().value("collapsed").toBool(); }));
    ASSERT_TRUE(until([&] { return r.xfer.markers().isEmpty(); }));
    EXPECT_EQ(r.xfer.activeCount(), 0);
}

TEST(Transfers, DropWithoutHoverAndOnACroppedRemoteAppWindow) {
    Rig r;
    // A RemoteApp window drawn as a crop of the session surface: core wants window-local pixels.
    ASSERT_TRUE(r.xfer.drop(Rig::win("win:7"), r.urls({r.fileA, r.folder}), 350, 260, 50, 60));
    ASSERT_EQ(r.backend.transferRequests.size(), 1);
    const QVariantMap req = r.backend.transferRequests[0].toMap();
    EXPECT_EQ(req.value("x").toInt(), 50);
    EXPECT_EQ(req.value("y").toInt(), 60);
    EXPECT_EQ(req.value("windowId").toULongLong(), 7u);
    EXPECT_EQ(req.value("paths").toStringList(), (QStringList{r.fileA, r.folder}));
    EXPECT_FALSE(req.contains("transferId"));
    // A drop answered with an error: no marker, a notice.
    r.backend.transferResponder = [](const QVariantMap&) { return QVariantMap{}; };
    bool noticed = false;
    QObject::connect(&r.backend, &ShellBackend::notification,
                     [&](const QString&, const QString& title, const QString&) { noticed = title == "Drop failed"; });
    r.xfer.drop(Rig::win("forge:5"), r.urls({r.fileA}), 1, 1, 1, 1);
    EXPECT_TRUE(noticed);
}

TEST(Transfers, FilePasteRequiresConfirmationForTheSameClipboardAndConnectedTarget) {
    Rig r;
    r.backend.ep("forge")->hostClipboardReady = true;
    r.backend.publish();
    auto put = [](const QString& path) {
        auto* mime = new QMimeData;
        mime->setUrls({QUrl::fromLocalFile(path)});
        QGuiApplication::clipboard()->setMimeData(mime);
    };
    put(r.fileA);
    ASSERT_TRUE(r.xfer.offerFilePaste("forge:5"));
    EXPECT_TRUE(r.xfer.confirmation().value("filePaste").toBool());
    EXPECT_TRUE(r.backend.transferRequests.isEmpty());
    r.xfer.confirm(r.xfer.confirmation().value("id").toString(), false);
    EXPECT_TRUE(r.backend.transferRequests.isEmpty());
    ASSERT_TRUE(r.xfer.offerFilePaste("forge:5"));
    put(r.fileB);
    r.xfer.confirm(r.xfer.confirmation().value("id").toString(), true);
    EXPECT_TRUE(r.backend.transferRequests.isEmpty());
    ASSERT_TRUE(r.xfer.offerFilePaste("forge:5"));
    r.xfer.confirm(r.xfer.confirmation().value("id").toString(), true);
    ASSERT_EQ(r.backend.transferRequests.size(), 1);
    EXPECT_EQ(r.backend.transferRequests.first().toMap().value("paths").toStringList(), QStringList{r.fileB});
    QGuiApplication::clipboard()->clear();
}

TEST(Transfers, CrossZoneConfirmationIsAskedAndAnswered) {
    Rig r;
    const QString id(32, QLatin1Char('a'));
    const QVariantMap row{{"id", id},
                          {"state", "awaiting_confirmation"},
                          {"sourceName", "This computer"},
                          {"targetName", "win"},
                          {"sourceZone", "personal"},
                          {"targetZone", "work"},
                          {"files", 2},
                          {"totalBytes", 4000.0},
                          {"confirmationText", "Copy 2 files (4.0 KB) from This computer (personal) to win (work)?"},
                          {"active", true}};
    r.backend.setTransfers({row});
    EXPECT_EQ(r.xfer.confirmation().value("id").toString(), id) << "a waiting transfer opens the dialog";
    r.xfer.confirm(id, true);
    EXPECT_TRUE(r.backend.log.contains("transfer_confirm:" + id + ":1"));
    EXPECT_TRUE(r.xfer.confirmation().isEmpty());
    // Answered elsewhere (CLI, timeout): the dialog closes by itself.
    r.backend.requestConfirmation(row);
    EXPECT_FALSE(r.xfer.confirmation().isEmpty());
    QVariantMap refused = row;
    refused["state"] = "refused";
    refused["active"] = false;
    r.backend.setTransfers({refused});
    EXPECT_TRUE(r.xfer.confirmation().isEmpty());
}

TEST(Transfers, DragOutStartsALocalDragWithTheStagedFiles) {
    Rig r;
    QMimeData seen;
    r.xfer.setDragExecutor([&](QMimeData* mime) {
        seen.setUrls(mime->urls());
        seen.setData("application/x-remotewm-transfer", mime->data("application/x-remotewm-transfer"));
        return Qt::CopyAction;
    });
    r.xfer.beginDragOut("forge:5", 799, 300, 1);
    ASSERT_TRUE(r.xfer.dragOutActive());
    ASSERT_TRUE(r.backend.log.contains("drag_out:" + FakeBackend::sessionIdFor("forge") + ":5:799,300:1"));
    ASSERT_EQ(r.backend.heldTags.size(), 1);
    const QString id(32, QLatin1Char('d'));
    QVariantMap row{{"id", id},   {"state", "preparing"},  {"direction", "from_remote"},
                    {"files", 2}, {"sourceName", "forge"}, {"active", true}};
    r.backend.answerTransfer(r.backend.heldTags[0], row);
    pumpFor(20);
    EXPECT_TRUE(seen.urls().isEmpty()) << "no local drag before the manifest is known";
    row["state"] = "transferring";
    row["localPaths"] = QStringList{"/cache/remotewm/drops/x/files/a.txt", "/cache/remotewm/drops/x/files/b"};
    r.backend.setTransfers({row});
#ifdef _WIN32
    pumpFor(20);
    EXPECT_TRUE(seen.urls().isEmpty()) << "Explorer must not see files that are still being written";
    row["state"] = "complete";
    r.backend.setTransfers({row});
#endif
    ASSERT_TRUE(until([&] { return r.backend.log.contains("end_drag_out:" + id + ":1"); }));
    EXPECT_EQ(seen.urls().size(), 2);
    EXPECT_EQ(seen.urls()[0].toLocalFile(), "/cache/remotewm/drops/x/files/a.txt");
    EXPECT_EQ(seen.data("application/x-remotewm-transfer"), id.toLatin1())
        << "another remote window of this shell can relay it";
    EXPECT_FALSE(r.xfer.dragOutActive());

    // Released before the files were known: nothing is dropped.
    r.backend.heldTags.clear();
    r.xfer.beginDragOut("forge:5", 0, 10, 1);
    r.xfer.dragOutButtonReleased();
    const QString id2(32, QLatin1Char('e'));
    r.backend.answerTransfer(r.backend.heldTags[0], QVariantMap{{"id", id2}, {"state", "preparing"}});
    EXPECT_TRUE(r.backend.log.contains("end_drag_out:" + id2 + ":0"));
    // Only agent windows can be dragged out of.
    r.backend.heldTags.clear();
    r.xfer.beginDragOut("win:7", 0, 10, 1);
    EXPECT_TRUE(r.backend.heldTags.isEmpty());
}

TEST(Transfers, ReceivedFilesAreAnnouncedAndRdpCopiesLandOnTheClipboard) {
    Rig r;
    QString received;
    QObject::connect(&r.xfer, &TransferController::filesReceived,
                     [&](const QString& id, const QStringList&, const QString&) { received = id; });
    const QString id(32, QLatin1Char('f'));
    QVariantMap row{{"id", id},
                    {"state", "transferring"},
                    {"direction", "from_remote"},
                    {"mechanism", "rdp_clipboard_in"},
                    {"files", 1},
                    {"sourceName", "win"},
                    {"localPaths", QStringList{r.fileA}},
                    {"stagingDir", r.dir.path()},
                    {"active", true}};
    r.backend.setTransfers({row});
    EXPECT_TRUE(received.isEmpty());
    row["state"] = "complete";
    row["active"] = false;
    r.backend.setTransfers({row});
    EXPECT_EQ(received, id);
    const QMimeData* clip = QGuiApplication::clipboard()->mimeData();
    ASSERT_TRUE(clip);
    ASSERT_EQ(clip->urls().size(), 1);
    EXPECT_EQ(clip->urls()[0].toLocalFile(), r.fileA);
    EXPECT_TRUE(clip->data("x-special/gnome-copied-files").startsWith("copy\n"));
    // The tray offers show / copy for it.
    ASSERT_EQ(r.xfer.transfers().size(), 1);
    EXPECT_TRUE(r.xfer.transfers()[0].toMap().value("canShow").toBool());
}

TEST(Transfers, TrayExportsCompletedInboundFilesOnly) {
    Rig r;
    int drags = 0;
    r.xfer.setDragExecutor([&](QMimeData* mime) {
        ++drags;
        EXPECT_EQ(mime->urls(), QList<QUrl>{QUrl::fromLocalFile(r.fileA)});
        EXPECT_FALSE(mime->hasFormat("application/x-remotewm-transfer"));
        return Qt::CopyAction;
    });
    const QString id(32, QLatin1Char('a'));
    QVariantMap row{{"id", id},
                    {"state", "transferring"},
                    {"direction", "from_remote"},
                    {"files", 1},
                    {"localPaths", QStringList{r.fileA}}};
    r.backend.setTransfers({row});
    r.xfer.dragReceived(id);
    EXPECT_EQ(drags, 0);
    row["state"] = "complete";
    r.backend.setTransfers({row});
    r.xfer.dragReceived(id);
    EXPECT_EQ(drags, 1);
    r.backend.setShield(true);
    r.xfer.dragReceived(id);
    EXPECT_EQ(drags, 1);
}

TEST(Transfers, QmlPiecesRenderWithRealRows) {
    Rig r;
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("transfers", &r.xfer);
    engine.loadData(R"(
        import QtQuick
        import RemoteWM.Shell
        Window {
            width: 900; height: 600; visible: true
            Rectangle { anchors.fill: parent; color: "#20242c" }
            Item {
                id: area; x: 40; y: 40; width: 600; height: 400
                Repeater { model: transfers.markers; LandingMarker { required property var modelData; row: modelData } }
            }
            TransfersTray { objectName: "tray"; x: 700; y: 520; height: 40 }
            TransferBadge { anchors.fill: parent }
            TransferConfirmDialog { anchors.fill: parent }
        })",
                    QUrl("qrc:/transfer_test.qml"));
    ASSERT_FALSE(engine.rootObjects().isEmpty());
    auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
    ASSERT_TRUE(window);
    auto* tray = window->findChild<QQuickItem*>("tray");
    ASSERT_TRUE(tray);
    EXPECT_FALSE(tray->isVisible()) << "no transfers: no tray";
    ASSERT_TRUE(r.xfer.drop(Rig::win("forge:5"), r.urls({r.fileA}), 10, 10, 100, 80));
    const QString id = QStringLiteral("%1").arg(1, 32, 16, QLatin1Char('0'));
    r.backend.setTransfers({QVariantMap{{"id", id},
                                        {"state", "transferring"},
                                        {"files", 3},
                                        {"totalBytes", 3e9},
                                        {"bytesDone", 1e9},
                                        {"direction", "to_remote"},
                                        {"progress", 0.33},
                                        {"active", true},
                                        {"rate", 1.1e8},
                                        {"etaMs", 18000.0},
                                        {"sourceName", "This computer"},
                                        {"targetName", "forge"},
                                        {"createdMs", 1.0}}});
    pumpFor(50);
    EXPECT_TRUE(tray->isVisible());
    auto* badge = window->findChild<QQuickItem*>("transferBadge");
    ASSERT_TRUE(badge);
    r.xfer.dragEnter(Rig::win("forge:5"), r.urls({r.fileB}), {}, 200, 200);
    pumpFor(20);
    EXPECT_TRUE(badge->isVisible());
    r.xfer.dragLeave();
    pumpFor(20);
    EXPECT_FALSE(badge->isVisible());
    auto* confirm = window->findChild<QQuickItem*>("transferConfirm");
    ASSERT_TRUE(confirm);
    EXPECT_FALSE(confirm->isVisible());
    r.backend.requestConfirmation(QVariantMap{{"id", QString(32, QLatin1Char('c'))},
                                              {"state", "awaiting_confirmation"},
                                              {"files", 2},
                                              {"sourceName", "This computer"},
                                              {"targetName", "win"},
                                              {"sourceZone", "personal"},
                                              {"targetZone", "work"},
                                              {"totalBytes", 5000.0}});
    pumpFor(20);
    EXPECT_TRUE(confirm->isVisible());
}

TEST(Transfers, ADragOutDroppedOnAnotherHostIsARelayOnItsOwnHostAPlainDrop) {
    Rig r;
    const QString src(32, QLatin1Char('a'));
    r.backend.setTransfers({QVariantMap{{"id", src},
                                        {"state", "complete"},
                                        {"direction", "from_remote"},
                                        {"files", 1},
                                        {"sourceSessionId", FakeBackend::sessionIdFor("forge")},
                                        {"sourceName", "forge"},
                                        {"localPaths", QStringList{r.fileA}},
                                        {"active", false}}});
    // Onto another host: a relay (no paths, the source transfer).
    ASSERT_TRUE(r.xfer.drop(Rig::win("win:7"), r.urls({r.fileA}), 310, 210, 5, 5, src));
    QVariantMap req = r.backend.transferRequests.last().toMap();
    EXPECT_EQ(req.value("sourceTransferId").toString(), src);
    EXPECT_FALSE(req.contains("paths"));
    // Back onto the host it came from: the staged copy is dropped like local files.
    ASSERT_TRUE(r.xfer.drop(Rig::win("forge:5"), r.urls({r.fileA}), 10, 10, 5, 5, src));
    req = r.backend.transferRequests.last().toMap();
    EXPECT_FALSE(req.contains("sourceTransferId"));
    EXPECT_EQ(req.value("paths").toStringList(), QStringList{r.fileA});
}
