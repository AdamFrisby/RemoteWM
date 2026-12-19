// Windows-only experiment for the DesktopTestUi harness. A demo slot supplies routing metadata.
// The pixels and edits come from another process through a temporary local-only test transport.
#pragma once
#include <QProcess>
#include <QTcpServer>
#include <QTcpSocket>

#include "remotewm/render/frame_source_registry.h"

namespace {
class LocalFrames final : public remotewm::render::IFrameSource {
public:
    QByteArray pixels;
    quint64 serial = 0;
    std::function<void()> wake;
    void setWakeCallback(std::function<void()> cb) override { wake = std::move(cb); }
    std::optional<remotewm::render::FrameView> acquireLatest() override {
        if (!serial)
            return std::nullopt;
        remotewm::render::FrameView v;
        v.data = reinterpret_cast<const std::uint8_t*>(pixels.constData());
        v.size = pixels.size();
        v.width = 760;
        v.height = 480;
        v.stride = 760 * 4;
        v.sequence = serial;
        return v;
    }
    void release() override {}
};

class LoopbackDemo final : public DemoBackend {
public:
    using DemoBackend::DemoBackend;
    QProcess fixture;
    QTcpServer listener;
    QTcpSocket* peer = nullptr;
    std::shared_ptr<LocalFrames> frames = std::make_shared<LocalFrames>();
    quint64 localId = 0;
    QByteArray text;
    const QString slotId = QStringLiteral("dw-win-files");
    ~LoopbackDemo() override {
        if (peer)
            peer->disconnectFromHost();
        if (fixture.state() != QProcess::NotRunning)
            fixture.waitForFinished(3000);
    }
    bool attach() {
        if (!listener.listen(QHostAddress::LocalHost, 0))
            return false;
        fixture.start(QCoreApplication::applicationDirPath() + "/remotewm_local_fixture.exe",
                      {QString::number(listener.serverPort())});
        if (!fixture.waitForReadyRead(5000) || !listener.waitForNewConnection(3000))
            return false;
        peer = listener.nextPendingConnection();
        listener.close();
        if (!peer || peer->peerPort() != fixture.readLine().trimmed().toUShort())
            return false;
        const auto row = remoteWindows()->byId(slotId);
        localId = row.value("windowId").toULongLong();
        if (!localId || !exchange("frame"))
            return false;
        remotewm::render::FrameSourceRegistry::instance()->add(row.value("surfaceId").toString(), frames);
        return true;
    }
    // Synchronous request/reply is confined to this deterministic test.
    bool exchange(const QByteArray& request) {
        peer->write(request + '\n');
        while (!peer->canReadLine())
            if (!peer->waitForReadyRead(3000))
                return false;
        text = peer->readLine().trimmed();
        constexpr int bytes = 760 * 480 * 4;
        while (peer->bytesAvailable() < bytes)
            if (!peer->waitForReadyRead(3000))
                return false;
        frames->pixels = peer->read(bytes);
        ++frames->serial;
        if (frames->wake)
            frames->wake();
        return true;
    }
    void sendPointer(const remotewm::SessionId& session, const in::PointerEvent& ev, quint32 buttons, quint64 id,
                     const QString& surface) override {
        if (!localId || id != localId)
            return DemoBackend::sendPointer(session, ev, buttons, id, surface);
        if (ev.pressed && ev.button == in::PointerButton::Left)
            EXPECT_TRUE(exchange("click " + QByteArray::number(ev.x) + " " + QByteArray::number(ev.y)));
    }
    void sendKey(const remotewm::SessionId& session, const in::KeyEvent& ev, quint64 id) override {
        if (!localId || id != localId)
            return DemoBackend::sendKey(session, ev, id);
        if (ev.pressed && ev.unicode >= 32 && ev.unicode <= 126)
            EXPECT_TRUE(exchange("type " + QByteArray::number(unsigned(ev.unicode))));
    }
};

TEST(DesktopUi, LocalLoopbackSharesCompositorAndFocus) {
    const auto desk = topology({kFullHd});
    DesktopTestUi<LoopbackDemo> ui(desk);
    ASSERT_TRUE(ui.windows->start(desk));
    spin(150);
    ASSERT_TRUE(ui.backend.attach()) << ui.backend.fixture.errorString().toStdString();
    const auto local = ui.backend.slotId;
    const QString remote = "dw-forge-term";
    auto* w = ui.windows->windowForDisplay(0);
    ui.desktop->moveWindow(local, 400, 200);
    ui.desktop->moveWindow(remote, 300, 150);
    ui.desktop->activate(local);
    spin(80);
    const auto click = [&](QPointF p) {
        Ui::mouse(w, QEvent::MouseButtonPress, p);
        Ui::mouse(w, QEvent::MouseButtonRelease, p);
    };
    const auto type = [&] {
        Ui::key(w, true, Qt::Key_A, Qt::NoModifier, "a");
        Ui::key(w, false, Qt::Key_A, Qt::NoModifier);
        spin(50);
    };
    const QRect sample(400 + kBorder, 200 + kTitle + kBorder, 130, 32);
    const auto grab = [&] { return ui.windows->grabAll().copy(sample); };
    const QImage before = grab();
    ASSERT_EQ(ui.backend.text, "sample");
    click(sample.topLeft() + QPoint(100, 6));
    type();
    ASSERT_EQ(ui.backend.text, "samplea");
    const QImage edited = grab();
    EXPECT_NE(before, edited);
    ui.desktop->activate(remote);
    spin(50);
    EXPECT_NE(grab(), edited);
    click(sample.center());
    type();
    EXPECT_EQ(ui.backend.lastKeyWindow(), remote);
    EXPECT_EQ(ui.backend.text, "samplea");
    ui.desktop->activate(local);
    spin(50);
    EXPECT_EQ(grab(), edited);
    click(sample.topLeft() + QPoint(1, 6));
    type();
    EXPECT_EQ(ui.backend.text, "asamplea");
}
}  // namespace
