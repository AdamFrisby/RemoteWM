#include "platform/tray_icon.h"

#include <QAction>
#include <QApplication>
#include <QIcon>
#include <QMenu>
#include <QSystemTrayIcon>

#include "shell_backend.h"
#include "shell_controller.h"
#include "variant_list_model.h"

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
bool needsAttention(const QString& state) {
    return state == S("Authentication required") || state == S("Identity not trusted") ||
           state == S("Identity changed") || state == S("Error");
}
}  // namespace

TrayIcon::TrayIcon(ShellBackend* backend, ShellController* shell, std::function<void()> raise, QObject* parent)
    : QObject(parent), m_backend(backend), m_shell(shell), m_raise(std::move(raise)) {
    QIcon icon = QIcon::fromTheme(S("io.remotewm.Shell"));
    if (icon.isNull())
        icon = QIcon::fromTheme(S("krdc"), QIcon::fromTheme(S("preferences-desktop-remote-desktop")));
    m_tray = new QSystemTrayIcon(icon, this);
    m_menu = new QMenu();
    m_tray->setContextMenu(m_menu);
    connect(m_menu, &QMenu::aboutToShow, this, &TrayIcon::rebuildMenu);
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
        if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick)
            m_raise();
    });
    connect(m_backend, &ShellBackend::endpointsChanged, this, &TrayIcon::refresh);
    connect(m_backend, &ShellBackend::coreStateChanged, this, &TrayIcon::refresh);
    rebuildMenu();  // Plasma reads the exported menu before the first click
    refresh();
}

TrayIcon::~TrayIcon() {
    delete m_menu;
}

bool TrayIcon::available() const {
    return QSystemTrayIcon::isSystemTrayAvailable();
}

void TrayIcon::setVisible(bool on) {
    m_tray->setVisible(on);
}

QString TrayIcon::statusText() const {
    if (m_backend->coreState() != S("connected"))
        return S("remotewm-core is not running");
    int total = 0, live = 0, attention = 0;
    for (const QVariantMap& e : m_backend->endpoints()->rows()) {
        if (e.value(S("kind")).toString() == S("projection"))
            continue;
        ++total;
        const QString st = e.value(S("state")).toString();
        live += st == S("Live") || st == S("Background") || st == S("Output paused");
        attention += needsAttention(st);
    }
    if (total == 0)
        return S("No machines yet");
    QString t = S("%1 of %2 machines live").arg(live).arg(total);
    if (attention)
        t += S(" · %1 need%2 attention").arg(attention).arg(attention == 1 ? S("s") : QString());
    return t;
}

void TrayIcon::refresh() {
    const QString status = statusText();
    m_tray->setToolTip(S("RemoteWM\n") + status);
    if (!m_menu->actions().isEmpty())
        m_menu->actions().first()->setText(status);
}

void TrayIcon::rebuildMenu() {
    m_menu->clear();
    QAction* status = m_menu->addAction(statusText());
    status->setEnabled(false);
    m_menu->addSeparator();
    m_menu->addAction(QIcon::fromTheme(S("window")), S("Show RemoteWM"), this, [this] { m_raise(); });
    QMenu* quick = m_menu->addMenu(QIcon::fromTheme(S("network-connect")), S("Connect"));
    int n = 0;
    for (const QVariantMap& e : m_backend->endpoints()->rows()) {
        if (e.value(S("kind")).toString() == S("projection") || n >= 20)
            continue;
        ++n;
        const QString id = e.value(S("id")).toString(), st = e.value(S("state")).toString();
        const QString label = e.value(S("name")).toString() + S("  —  ") + st;
        quick->addAction(label, this, [this, id] {
            m_raise();
            m_shell->invoke(S("session.reconnect"), {{S("endpointId"), id}});
        });
    }
    if (n == 0)
        quick->addAction(S("No machines yet"))->setEnabled(false);
    m_menu->addAction(QIcon::fromTheme(S("search")), S("Command palette…"), this, [this] {
        m_raise();
        m_shell->invoke(S("palette.open"));
    });
    m_menu->addSeparator();
    m_menu->addAction(QIcon::fromTheme(S("configure")), S("Set up RemoteWM…"), this, [this] {
        m_raise();
        m_shell->invoke(S("onboarding.open"));
    });
    m_menu->addAction(QIcon::fromTheme(S("tools-report-bug")), S("Report a problem…"), this, [this] {
        m_raise();
        m_shell->invoke(S("support.report"));
    });
    m_menu->addSeparator();
    m_menu->addAction(QIcon::fromTheme(S("application-exit")), S("Quit RemoteWM"), qApp, &QCoreApplication::quit);
}
