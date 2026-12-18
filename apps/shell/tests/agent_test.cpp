#include <gtest/gtest.h>

#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>

#include "agent_server.h"
#include "desktop_controller.h"
#include "fake_backend.h"
#include "remotewm/render/frame_source_registry.h"
#include "remotewm/render/test_pattern_source.h"
#include "shell_controller.h"
#include "shell_settings.h"
#include "workspace_controller.h"

namespace {
using Json = QJsonObject;

struct AgentTest : testing::Test {
    FakeBackend backend;
    ShellSettings settings;
    WorkspaceController workspace{&backend, &settings};
    ShellController shell{&backend, &workspace, &settings};
    QTemporaryDir dir;
    std::unique_ptr<DesktopController> desktop;
    std::unique_ptr<AgentServer> server;
    AgentServer::Peer peer;
    const QString one = FakeBackend::endpointId("one"), two = FakeBackend::endpointId("two");
    QString target;

    void SetUp() override {
        backend.add("one", 1);
        backend.add("two", 2);
        workspace.setInitialTopology(*remotewm::layout::standardTopology("ultrawide-only"));
        desktop = std::make_unique<DesktopController>(&backend, &workspace, &shell);
        shell.setMode("desktop");
        backend.addDesktopWindow("a", "one", 11, {800, 600});
        backend.addDesktopWindow("b", "two", 12, {800, 600});
        desktop->syncNow();
        desktop->activate("a");
        backend.log.clear();
    }

    Json rpc(QString method, Json params = {}) {
        const Json request{{"jsonrpc", "2.0"}, {"id", "test"}, {"method", method}, {"params", params}};
        auto reply = QJsonDocument::fromJson(server->handle(peer, QJsonDocument(request).toJson())).object();
        EXPECT_EQ(reply.value("id").toString(), "test");
        return reply;
    }

    Json invoke(QString name, Json args = {}) { return rpc("tools/call", {{"name", name}, {"arguments", args}}); }

    Json call(QString name, Json args = {}, bool shouldFail = false) {
        const auto reply = invoke(name, args);
        EXPECT_TRUE(reply.contains("result")) << QJsonDocument(reply).toJson().constData();
        const auto result = reply.value("result").toObject();
        EXPECT_EQ(result.value("isError").toBool(), shouldFail) << QJsonDocument(result).toJson().constData();
        return result.value("structuredContent").toObject();
    }

    void start(bool control = true, bool transfers = false, bool share = false) {
        AgentServer::Grants grants{{one}, control, transfers, share ? QDir(dir.path()).canonicalPath() : QString()};
        server = std::make_unique<AgentServer>(shell, *desktop, grants);
        ASSERT_TRUE(server->listen(dir.filePath("core")));
        EXPECT_TRUE(rpc("tools/list").contains("error"));
        EXPECT_TRUE(rpc("initialize", {{"protocolVersion", "2025-11-25"}}).contains("result"));
        EXPECT_TRUE(rpc("tools/list").contains("error"));
        EXPECT_EQ(server->handle(peer, R"({"jsonrpc":"2.0","method":"notifications/initialized"})"), "-");
        const auto windows = call("windows").value("windows").toArray();
        ASSERT_EQ(windows.size(), 1);
        target = windows.first().toObject().value("target").toString();
        ASSERT_FALSE(target.isEmpty());
    }
};

TEST_F(AgentTest, ObservationGrantFiltersDiscoveryAndDispatch) {
    ASSERT_NO_FATAL_FAILURE(start(false));
    EXPECT_EQ(call("machines").value("machines").toArray().size(), 1);
    call("windows", {{"endpoint", two}}, true);
    call("screenshot", {{"target", two + "/" + FakeBackend::sessionIdFor("two") + "/b"}}, true);
    EXPECT_EQ(rpc("tools/list").value("result").toObject().value("tools").toArray().size(), 4);
    EXPECT_TRUE(invoke("window", {{"target", target}, {"action", "close"}}).contains("error"));
    EXPECT_TRUE(invoke("transfers").contains("error"));
    EXPECT_TRUE(invoke("windows", {{"extra", true}}).contains("error"));
    EXPECT_TRUE(server->handle(peer, "{").contains("-32700"));
    server->stop();
    EXPECT_FALSE(server->enabled());
    call("machines", {}, true);
}

TEST_F(AgentTest, CropUsesTargetPixelsAndRespectsLocks) {
    ASSERT_NO_FATAL_FAILURE(start(false));
    namespace r = remotewm::render;
    auto* registry = r::FrameSourceRegistry::instance();
    registry->add("surface:own-a", std::make_shared<r::TestPatternFrameSource>(r::TestPatternFrameSource::Config{}));
    const Json crop{{"target", target}, {"x", 30}, {"y", 40}, {"width", 32}, {"height", 24}};
    const auto image = invoke("screenshot", crop).value("result").toObject().value("content").toArray();
    call("screenshot", {{"target", target}, {"x", 799}, {"width", 2}}, true);
    registry->remove("surface:own-a");
    ASSERT_EQ(image.size(), 2);
    const auto png = QByteArray::fromBase64(image.at(1).toObject().value("data").toString().toLatin1());
    EXPECT_EQ(QImage::fromData(png, "PNG").size(), QSize(32, 24));
    backend.eps.front().consoleState = "secure_desktop";
    backend.publish();
    EXPECT_TRUE(call("windows").value("windows").toArray().isEmpty());
    backend.setShield(true);
    call("windows", {}, true);
}

TEST_F(AgentTest, InputIsBalancedAndBoundToLiveFocus) {
    ASSERT_NO_FATAL_FAILURE(start());
    Json click{{"target", target}, {"action", "click"}, {"x", 10}, {"y", 12}};
    call("pointer", click);
    auto events = backend.only("ptr:");
    ASSERT_EQ(events.size(), 3);
    EXPECT_TRUE(events.at(1).contains("one:press:10,12:buttons=1:win=11"));
    EXPECT_TRUE(events.last().contains("release:10,12:buttons=0"));
    Json chord{{"target", target}, {"chord", "Ctrl+A"}};
    call("key", chord);
    EXPECT_EQ(backend.only("key:").size(), 4);
    call("type_text", {{"target", target}, {"text", "ok\n"}}, true);
    click["x"] = 800;
    call("pointer", click, true);
    click["x"] = 1.5;
    EXPECT_TRUE(invoke("pointer", click).contains("error"));
    desktop->activate("b");
    call("key", chord, true);
    call("window", {{"target", target}, {"action", "focus"}});
    chord["target"] = one + "/stale/a";
    call("key", chord, true);
    EXPECT_EQ(backend.only("ptr:").size(), 3);
    EXPECT_EQ(backend.only("key:").size(), 4);
}

TEST_F(AgentTest, LaunchOnlyUsesAuthorisedCatalogue) {
    ASSERT_NO_FATAL_FAILURE(start());
    backend.catalogue[one] = {QVariantMap{{"name", "Editor"}, {"id", "org.editor"}}};
    call("launch", {{"endpoint", one}, {"app", "arbitrary"}}, true);
    call("launch", {{"endpoint", two}, {"app", "org.editor"}}, true);
    call("launch", {{"endpoint", one}, {"app", "org.editor"}});
    EXPECT_EQ(backend.only("launch:"), QStringList{"launch:one:org.editor"});
}

TEST_F(AgentTest, TransferScopeAndOperationTracking) {
    ASSERT_NO_FATAL_FAILURE(start(false, true));
    QVariantMap incoming{{"id", "in"}, {"sourceEndpointId", one}, {"direction", "from_remote"}, {"state", "offered"}};
    QVariantMap hidden{{"id", "hidden"}, {"sourceEndpointId", one}, {"targetEndpointId", two}, {"active", true}};
    backend.setTransfers({incoming, hidden});
    EXPECT_EQ(call("transfers").value("transfers").toArray().size(), 1);
    call("cancel_transfer", {{"transfer", "hidden"}}, true);
    EXPECT_TRUE(invoke("confirm_transfer", {{"transfer", "in"}}).contains("error"));
    EXPECT_TRUE(invoke("send_files").contains("error"));
    backend.holdTransferAnswers = true;
    const auto op = call("accept_files", {{"transfer", "in"}}).value("operation").toString();
    ASSERT_FALSE(op.isEmpty());
    EXPECT_EQ(call("transfers", {{"operation", op}}).value("status").toString(), "pending");
    incoming["state"] = "complete";
    backend.setTransfers({incoming, hidden});
    backend.answerTransfer(op, incoming);
    EXPECT_EQ(call("transfers", {{"operation", op}}).value("transfers").toArray().size(), 1);
    call("relay_files", {{"target", target}, {"x", 2}, {"y", 3}, {"transfer", "in"}}, true);
    ASSERT_EQ(backend.transferRequests.size(), 1);
    EXPECT_EQ(backend.transferRequests.first().toMap().value("transferId").toString(), "in");
    EXPECT_TRUE(backend.only("transfer_confirm:").isEmpty());
}

TEST_F(AgentTest, UploadsRequireAChildOfTheShare) {
    ASSERT_NO_FATAL_FAILURE(start(false, true, true));
    QFile file(dir.filePath("note.txt"));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.close();
    Json args{{"target", target}, {"x", 0}, {"y", 0}, {"path", "note.txt"}};
    call("send_files", args);
    for (const QString& path : QStringList{"../note.txt", "sub/../note.txt", file.fileName(), ".", "note.txt:stream"}) {
        args["path"] = path;
        call("send_files", args, true);
    }
#ifndef Q_OS_WIN
    ASSERT_TRUE(file.link(dir.filePath("link")));
    args["path"] = "link";
    call("send_files", args, true);
#endif
    ASSERT_EQ(backend.transferRequests.size(), 1);
    EXPECT_EQ(backend.transferRequests.first().toMap().value("paths").toStringList(),
              QStringList{QFileInfo(file).canonicalFilePath()});
}

TEST_F(AgentTest, UnsupportedFileDragDoesNotPressTheButton) {
    ASSERT_NO_FATAL_FAILURE(start(true, true));
    backend.eps.front().seamlessSource = "rail";
    backend.publish();
    call("fetch_files", {{"target", target}, {"x", 10}, {"y", 10}, {"toX", 50}, {"toY", 10}}, true);
    EXPECT_TRUE(backend.only("ptr:").isEmpty());
}

TEST_F(AgentTest, DragFinishesOnlyAfterReceivingFiles) {
    ASSERT_NO_FATAL_FAILURE(start(true, true));
    const Json args{{"target", target}, {"x", 20}, {"y", 20}, {"toX", 50}, {"toY", 50}};
    auto op = call("fetch_files", args).value("operation").toString();
    ASSERT_FALSE(op.isEmpty());
    EXPECT_EQ(backend.only("drag_out:").size(), 1);
    QVariantMap row{{"id", "drag"}, {"sourceEndpointId", one}, {"active", true}, {"state", "transferring"}};
    backend.setTransfers({row});
    backend.answerTransfer(op, row);
    EXPECT_TRUE(backend.only("end_drag_out:").isEmpty());
    row["active"] = false;
    row["state"] = "complete";
    backend.setTransfers({row});
    EXPECT_EQ(backend.only("end_drag_out:"), QStringList{"end_drag_out:drag:1"});
}
}  // namespace
