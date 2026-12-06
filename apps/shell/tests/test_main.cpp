#include <gtest/gtest.h>

#include <QGuiApplication>
#include <QQuickWindow>

#include "remotewm/render/remote_surface_item.h"

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QQuickWindow::setSceneGraphBackend(QStringLiteral("software"));
    QGuiApplication app(argc, argv);
    remotewm::render::registerQmlTypes();
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
