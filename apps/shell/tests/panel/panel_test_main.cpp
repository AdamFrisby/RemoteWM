// QtQuickTest runner for the desktop-mode panel (apps/shell/qml/desktop/panel): tst_*.qml in this directory drive
// the real components from the Rws.Shell module against MockDesktop.qml, offscreen with the software renderer.
#include <QtQuickTest/quicktest.h>

int main(int argc, char** argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    if (qEnvironmentVariableIsEmpty("QT_QUICK_BACKEND"))
        qputenv("QT_QUICK_BACKEND", "software");
    return quick_test_main(argc, argv, "panel", QUICK_TEST_SOURCE_DIR);
}
