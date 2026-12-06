// System tray entry (StatusNotifierItem on Plasma through Qt's D-Bus tray, Windows notification area elsewhere):
// connection status at a glance, quick connect, and the shell's own entry points. Needs QApplication (Qt Widgets).
#pragma once
#include <QObject>
#include <QPointer>
#include <functional>

class QMenu;
class QSystemTrayIcon;
class ShellBackend;
class ShellController;

class TrayIcon : public QObject {
    Q_OBJECT
public:
    // `raise` shows and activates the shell's windows (also after they were closed to the tray).
    TrayIcon(ShellBackend* backend, ShellController* shell, std::function<void()> raise, QObject* parent = nullptr);
    ~TrayIcon() override;
    bool available() const;  // the desktop has a tray / StatusNotifierWatcher
    void setVisible(bool on);
    // "2 of 5 machines live · 1 needs attention" (also the tooltip).
    QString statusText() const;

private:
    void rebuildMenu();
    void refresh();
    ShellBackend* m_backend;
    ShellController* m_shell;
    std::function<void()> m_raise;
    QSystemTrayIcon* m_tray = nullptr;
    QMenu* m_menu = nullptr;
};
