#pragma once

#include <QObject>
#include <QPointer>
#include <QUrl>

class QDialog;
class ShellBackend;
class TransferController;

// OS activation may come from another application. It can only present a choice.
class OpenWith final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool registered READ registered NOTIFY registrationChanged)
public:
    OpenWith(ShellBackend& backend, TransferController& transfers);
    ~OpenWith() override;
    static QString commandFor(const QString& argument);
    static QUrl decode(const QString& command);
    void present(const QString& command);

    bool registered() const;
    Q_INVOKABLE bool setRegistered(bool enable);
signals:
    void registrationChanged();

private:
    ShellBackend& backend_;
    TransferController& transfers_;
    QPointer<QDialog> dialog_;
};
