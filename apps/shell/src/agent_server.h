// Opt-in local automation for the running shell. Grants live only for this launch.
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QVariantMap>

#include "remotewm/ipc/server.h"

class ShellController;
class DesktopController;
class ShellBackend;

class AgentServer final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled NOTIFY changed)
    Q_PROPERTY(QString description READ description NOTIFY changed)

public:
    struct Grants {
        QSet<QString> endpoints;
        bool control = false;
        bool transfers = false;
        QString share;
    };
    struct Peer {
        enum class State { New, Initializing, Ready } state = State::New;
    };
    AgentServer(ShellController& shell, DesktopController& desktop, Grants grants);
    bool listen(const QString& corePath);
    bool enabled() const { return m_enabled; }
    QString description() const;
    Q_INVOKABLE void stop();
    // One JSON-RPC message in, one out. "-" acknowledges a notification to the stdio bridge.
    QByteArray handle(Peer& peer, const QByteArray& request);

signals:
    void changed();

private:
    QJsonArray tools() const;
    QJsonObject call(const QString& name, const QJsonObject& args);
    QJsonObject transfer(const QString& name, const QJsonObject& args, const QVariantMap& window);
    QJsonObject observe(const QVariantMap& window, const QJsonObject& args) const;
    QJsonObject input(const QString& name, const QJsonObject& args, const QVariantMap& window);
    QVariantMap target(const QString& id) const;
    QVariantMap allowedTransfer(const QString& id) const;
    bool visibleTransfer(const QVariantMap& row) const;
    bool available() const;
    bool canInput(const QVariantMap& ep, const QVariantMap& window) const;
    void finishDrags();

    ShellController& m_shell;
    DesktopController& m_desktop;
    ShellBackend& m_backend;
    Grants m_grants;
    remotewm::ipc::Server m_server;
    bool m_enabled = false;
    QHash<QString, QJsonObject> m_operations;
    QSet<QString> m_dragIds;
    QString m_pendingDrag;
};
