// QtQuickTest runner for the desktop-mode panel (apps/shell/qml/desktop/panel): tst_*.qml in this directory drive
// the real components from the RemoteWM.Shell module against MockDesktop.qml, offscreen with the software renderer.
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlPropertyMap>
#include <QtQuickTest/quicktest.h>

// Gives the engine a `desktop` context property, as remotewm-shell does, so tst_context.qml can check that Taskbar and
// StartMenu pick it up when nothing is injected. Every other test injects its own MockDesktop.
class Setup : public QObject {
    Q_OBJECT
public slots:
    void qmlEngineAvailable(QQmlEngine* engine) {
        auto* desktop = new QQmlPropertyMap(engine);
        desktop->insert(QStringLiteral("settings"), QVariantMap{{QStringLiteral("taskbarPosition"), QStringLiteral("top")},
                                                               {QStringLiteral("taskbarHeight"), 58},
                                                               {QStringLiteral("showHostLabels"), false}});
        desktop->insert(QStringLiteral("taskbarEntries"), QVariantList{});
        desktop->insert(QStringLiteral("hosts"), QVariantList{});
        desktop->insert(QStringLiteral("desktops"), QVariantList{QVariantMap{{QStringLiteral("index"), 0},
                                                                             {QStringLiteral("name"), QStringLiteral("Only")},
                                                                             {QStringLiteral("windowCount"), 0}}});
        desktop->insert(QStringLiteral("currentDesktop"), 0);
        desktop->insert(QStringLiteral("contextMarker"), QStringLiteral("from-context"));
        engine->rootContext()->setContextProperty(QStringLiteral("desktop"), desktop);
    }
};

int main(int argc, char** argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    if (qEnvironmentVariableIsEmpty("QT_QUICK_BACKEND"))
        qputenv("QT_QUICK_BACKEND", "software");
    Setup setup;
    return quick_test_main_with_setup(argc, argv, "panel", QUICK_TEST_SOURCE_DIR, &setup);
}

#include "panel_test_main.moc"
