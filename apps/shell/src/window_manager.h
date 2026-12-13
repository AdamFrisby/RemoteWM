// One QQuickWindow per local display (design §20.2, DISP-001), all created from the same QML component and
// sharing the backend, WorkspaceController and ShellController of one engine. Display hot-plug is observed here
// and handed to WorkspaceController's debouncer; once the topology settles the windows are reconciled with it
// (kept for displays that are still there, created for new ones, destroyed for removed ones).
#pragma once
#include <QHash>
#include <QImage>
#include <QObject>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QSize>
#include <optional>
#include <vector>

#include "remotewm/layout/topology.h"
#include "shell_controller.h"
#include "workspace_controller.h"

class QScreen;

class WindowManager : public QObject {
    Q_OBJECT
public:
    struct Options {
        bool fill = false;  // cover each display without asking the platform for full-screen state (headless rendering)
        bool primaryOnly = false;  // only the primary display takes part (the layout collapses onto it)
        QSize size;                // windowed mode: size of the primary display's window
    };
    WindowManager(QQmlEngine* engine, WorkspaceController* workspace, ShellController* shell, Options options,
                  QObject* parent = nullptr);
    ~WindowManager() override;

    // Topology of the screens Qt reports right now.
    static remotewm::layout::Topology topologyFromScreens(bool primaryOnly);
    // Start with the real screens, or with a simulated topology (headless screenshots, tests, development): the
    // windows are then placed at the simulated display rectangles instead of on QScreens.
    bool start(std::optional<remotewm::layout::Topology> simulated = std::nullopt);
    // Simulated hot-plug: goes through the same debouncer as a real display change.
    void simulateDisplayChange(const remotewm::layout::Topology& t);
    bool simulated() const { return m_simulated; }

    QList<QQuickWindow*> displayWindows() const;
    QQuickWindow* windowForDisplay(int displayIndex) const;
    // Every visible shell window (display windows and seamless windows) composed at its global position.
    QImage grabAll() const;
    QString lastError() const { return m_error; }
    // Watches a display window's device pixel ratio (fractional scaling, below).
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    struct Entry {
        QString key;  // display identity the window belongs to
        QPointer<QQuickWindow> window;
    };
    void syncWindows();
    void applyFullscreen();
    struct WindowedState {
        QRect geometry;
        bool maximised;
    };
    QHash<QString, WindowedState> m_windowed;
    void modeChanged();  // tiles <-> desktop: the per-display windows are rebuilt from the other component
    void screensChanged();
    void watchScreen(QScreen* s);
    static QString displayKey(const remotewm::layout::DisplayInfo& d);
    QQuickWindow* createWindow(int displayIndex);
    void placeWindow(QQuickWindow* w, int displayIndex, bool fresh);

    QQmlEngine* m_engine;
    WorkspaceController* m_workspace;
    ShellController* m_shell;
    Options m_options;
    QQmlComponent m_component;         // tile workspace window (DisplayWindow)
    QQmlComponent m_desktopComponent;  // desktop surface (DesktopWindow, ADR 0010), loaded on first use
    bool m_desktop = false;            // which of the two the current display windows are
    bool m_started = false, m_fallingBack = false;
    std::vector<Entry> m_entries;
    QPointer<QObject> m_seamlessHost;
    bool m_simulated = false;
    QString m_error;
};
