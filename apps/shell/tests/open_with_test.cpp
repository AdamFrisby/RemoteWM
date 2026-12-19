#include "platform/open_with.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTemporaryFile>

#include "fake_backend.h"
#include "transfer_controller.h"

namespace {
TEST(OpenWith, ForwardsOneLocalFileOrWebLink) {
    const auto path = QDir::temp().absoluteFilePath("résumé #1.txt");
    EXPECT_EQ(OpenWith::decode(OpenWith::commandFor(path)).toLocalFile(), path);
    const auto link = QStringLiteral("https://example.org/x?a=hello%20there");
    EXPECT_EQ(OpenWith::decode(OpenWith::commandFor(link)).toEncoded(), link.toUtf8());
    for (const auto& value : {"relative.txt", "file://server/a", "file:////server/a", "file:///a%00b",
                              "https://user:secret@site/", "javascript:run()", "https://site/%0A", "ftp://site/"})
        EXPECT_TRUE(OpenWith::commandFor(value).isEmpty()) << value;
    EXPECT_FALSE(OpenWith::decode("open:malformed!").isValid());
    EXPECT_FALSE(OpenWith::decode("open:" + QString(6000, 'a')).isValid());
}

class RecordingBackend : public FakeBackend {
public:
    bool openWebLink(const QString& session, const QByteArray& url) override {
        sentTo = session;
        sent = url;
        return true;
    }
    QString sentTo;
    QByteArray sent;
};

class OpenWithDialog : public testing::Test {
protected:
    RecordingBackend backend;
    TransferController transfers{&backend};
    OpenWith chooser{backend, transfers};
    QDialog* dialog = nullptr;
    QComboBox* targets = nullptr;
    QPushButton* send = nullptr;

    void SetUp() override {
        backend.add("forge", 1);
        backend.ep("forge")->tier = "remotewm_host";
        backend.publish();
        backend.addDesktopWindow("forge:5", "forge", 5, {800, 600});
    }
    void present(const QString& item) {
        chooser.present(OpenWith::commandFor(item));
        for (auto* w : QApplication::topLevelWidgets())
            if (w->isVisible() && w->windowTitle() == "Open with RemoteWM")
                dialog = qobject_cast<QDialog*>(w);
        ASSERT_TRUE(dialog);
        targets = dialog->findChild<QComboBox*>();
        ASSERT_TRUE(targets);
        auto* buttons = dialog->findChild<QDialogButtonBox*>();
        ASSERT_TRUE(buttons);
        for (auto* b : buttons->buttons())
            if (buttons->buttonRole(b) == QDialogButtonBox::ActionRole)
                send = qobject_cast<QPushButton*>(b);
        ASSERT_TRUE(send);
        EXPECT_FALSE(send->isEnabled());
        EXPECT_FALSE(send->isDefault());
    }
};

#ifdef Q_OS_LINUX
TEST_F(OpenWithDialog, RegistersInUserApplicationsAndPreservesEditedEntries) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    struct Restore {
        QByteArray prior = qgetenv("XDG_DATA_HOME");
        ~Restore() {
            if (prior.isNull())
                qunsetenv("XDG_DATA_HOME");
            else
                qputenv("XDG_DATA_HOME", prior);
        }
    } restore;
    qputenv("XDG_DATA_HOME", dir.path().toUtf8());
    ASSERT_TRUE(chooser.setRegistered(true));
    QFile entry(dir.filePath("applications/io.remotewm.OpenWith.desktop"));
    ASSERT_TRUE(entry.open(QIODevice::ReadOnly));
    const auto data = entry.readAll();
    EXPECT_TRUE(data.contains(" --open %u\n"));
    EXPECT_TRUE(data.contains("x-scheme-handler/https;"));
    entry.close();
    ASSERT_TRUE(chooser.setRegistered(false));
    EXPECT_FALSE(entry.exists());
    ASSERT_TRUE(entry.open(QIODevice::NewOnly | QIODevice::WriteOnly));
    entry.write("user entry");
    entry.close();
    EXPECT_FALSE(chooser.registered());
    EXPECT_FALSE(chooser.setRegistered(true));
    EXPECT_TRUE(chooser.setRegistered(false));
    EXPECT_TRUE(entry.open(QIODevice::ReadOnly));
    EXPECT_EQ(entry.readAll(), "user entry");
}
#endif

TEST_F(OpenWithDialog, FileRequiresSelectionAndAnExplicitSend) {
    QTemporaryFile file;
    ASSERT_TRUE(file.open());
    file.write("test");
    file.close();
    ASSERT_NO_FATAL_FAILURE(present(file.fileName()));
    ASSERT_EQ(targets->count(), 1);
    targets->setCurrentIndex(0);
    ASSERT_TRUE(send->isEnabled());
    EXPECT_TRUE(backend.transferRequests.empty());
    send->click();
    ASSERT_EQ(backend.transferRequests.size(), 1);
    const auto req = backend.transferRequests.front().toMap();
    EXPECT_EQ(req.value("windowId").toInt(), 5);
    EXPECT_EQ(req.value("x").toInt(), 400);
    EXPECT_EQ(req.value("y").toInt(), 300);
    EXPECT_EQ(req.value("paths").toStringList(), QStringList{file.fileName()});
}

TEST_F(OpenWithDialog, RemovedWindowAndShieldCancelDelivery) {
    QTemporaryFile file;
    ASSERT_TRUE(file.open());
    ASSERT_NO_FATAL_FAILURE(present(file.fileName()));
    targets->setCurrentIndex(0);
    backend.removeWindow("forge:5");
    EXPECT_FALSE(send->isEnabled());
    backend.setShield(true);
    EXPECT_FALSE(dialog->isVisible());
    EXPECT_TRUE(backend.transferRequests.empty());
}

TEST_F(OpenWithDialog, LinksTrackPermissionAndRequireReselectionAfterDisconnect) {
    ASSERT_NO_FATAL_FAILURE(present("https://example.org/"));
    EXPECT_EQ(targets->count(), 0);
    backend.ep("forge")->webLinksReady = true;
    backend.publish();
    ASSERT_EQ(targets->count(), 1);
    targets->setCurrentIndex(0);
    backend.ep("forge")->live = false;
    backend.publish();
    EXPECT_FALSE(send->isEnabled());
    backend.ep("forge")->live = true;
    backend.publish();
    EXPECT_FALSE(send->isEnabled());
    EXPECT_TRUE(backend.sent.isEmpty());
    targets->setCurrentIndex(0);
    send->click();
    EXPECT_EQ(backend.sentTo, FakeBackend::sessionIdFor("forge"));
    EXPECT_EQ(backend.sent, "https://example.org/");
}
}  // namespace
