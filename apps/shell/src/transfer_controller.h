// File drag and drop in the shell (ADR 0012 phase 2), context property `transfers`.
//
// The shell never moves file bytes: a drop names local paths, core opens them, applies policy and drives the
// transfer. This object turns Qt drag events into core requests and core's transfer rows into UI state:
//   - drops onto remote windows (desktop mode frames, agentless remote desktops, tiles): cursor badge with what will
//     happen, speculative start after 300 ms of hover (cancelled on leave / Esc), the drop itself;
//   - landing markers at the drop point (they live in the target window's frame, so they follow it), collapsing to a
//     chip, error chips with the reason;
//   - the transfers tray (task bar / top rail): active and recent transfers, cancel, show in folder, accept files
//     copied on an RDP endpoint (they then land on this computer's clipboard);
//   - the cross-zone confirmation (hosts, count, size; never names);
//   - drag OUT of a remote window: when the pointer leaves a remote frame with a button held, core catches the
//     remote drag; as soon as the manifest is known a local QDrag starts with the staged files (text/uri-list).
//     Dropped on another remote window of this shell, the drop becomes a relay (application/x-remotewm-transfer);
//   - a desktop notification when files arrive on this computer.
#pragma once
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <functional>

#include "shell_backend.h"

class QMimeData;

class TransferController : public QObject {
    Q_OBJECT
    // Rows of backend.transferRows() plus UI fields: title, route ("from → to"), sizeText, progressText, etaText,
    // rateText, icon (file | stack | folder), finished, canCancel, canShow, canAccept, canCopy, tone (info | ok | warn
    // | error), visibleInTray. Newest first.
    Q_PROPERTY(QVariantList transfers READ transfers NOTIFY transfersChanged)
    Q_PROPERTY(int activeCount READ activeCount NOTIFY transfersChanged)
    Q_PROPERTY(double activeProgress READ activeProgress NOTIFY transfersChanged)  // 0..1 over active transfers
    // Landing markers: a transfer row plus windowId (remote window row id, or "tile:<session id>"), mx, my (marker
    // position inside the target's content area, shell pixels), collapsed.
    Q_PROPERTY(QVariantList markers READ markers NOTIFY markersChanged)
    // "<windowId>|<transfer id>" per marker; changes only when markers come or go (a stable Repeater model).
    Q_PROPERTY(QStringList markerKeys READ markerKeys NOTIFY markerKeysChanged)
    // While a drag hovers a remote target: {active, windowId, sceneX, sceneY, text, detail, kind (drop | paste |
    // clipboard | refuse), count, sizeText, progress (speculative prefetch 0..1, -1 = none)}.
    Q_PROPERTY(QVariantMap hover READ hover NOTIFY hoverChanged)
    // A transfer waiting for the user's cross-zone confirmation ({} = none).
    Q_PROPERTY(QVariantMap confirmation READ confirmation NOTIFY confirmationChanged)
    Q_PROPERTY(bool dragOutActive READ dragOutActive NOTIFY dragOutChanged)
    Q_PROPERTY(QString dragOutText READ dragOutText NOTIFY dragOutChanged)
    Q_PROPERTY(bool supported READ supported NOTIFY transfersChanged)

public:
    explicit TransferController(ShellBackend* backend, QObject* parent = nullptr);
    ~TransferController() override;

    QVariantList transfers() const { return m_rows; }
    int activeCount() const { return m_activeCount; }
    double activeProgress() const { return m_activeProgress; }
    QVariantList markers() const { return m_markerRows; }
    QStringList markerKeys() const { return m_markerKeys; }
    Q_INVOKABLE QVariantMap marker(const QString& id) const;  // a row of `markers` by transfer id ({} = none)
    QVariantMap hover() const { return m_hover; }
    QVariantMap confirmation() const { return m_confirmation; }
    bool dragOutActive() const { return !m_dragOut.tag.isEmpty() || !m_dragOut.id.isEmpty(); }
    QString dragOutText() const { return m_dragOut.text; }
    bool supported() const { return m_backend->transfersSupported(); }

    // ---- drops onto remote targets. target: {windowId: remote window row id} or {sessionId, endpointId} (a tile).
    // urls: the drag's URLs (only local files are accepted). sceneX/Y: pointer in the window's scene (badge).
    Q_INVOKABLE QVariantMap dragEnter(const QVariantMap& target, const QVariantList& urls, const QStringList& formats,
                                      qreal sceneX, qreal sceneY, const QString& sourceTransfer = {});
    Q_INVOKABLE void dragMove(qreal sceneX, qreal sceneY);
    Q_INVOKABLE void dragLeave();
    // remoteX/Y: the drop point in remote pixels as RemoteSurface.mapToRemote() gives it; markerX/Y: where the landing
    // marker goes inside the target's content area. sourceTransfer: the application/x-remotewm-transfer of a drag that
    // started in another remote window (relay). Returns false when the drop is refused (the badge said why).
    Q_INVOKABLE bool drop(const QVariantMap& target, const QVariantList& urls, qreal remoteX, qreal remoteY,
                          qreal markerX, qreal markerY, const QString& sourceTransfer = {});
    bool offerFilePaste(const QString& window);
    // ---- tray / markers
    Q_INVOKABLE void cancel(const QString& id);
    Q_INVOKABLE void confirm(const QString& id, bool allow);
    Q_INVOKABLE void review(const QString& id);  // (re)open the confirmation of a transfer waiting for it
    Q_INVOKABLE void accept(
        const QString& id);  // files copied on an RDP endpoint: fetch them, then the clipboard has them
    Q_INVOKABLE void showInFolder(const QString& id);
    Q_INVOKABLE void copyToClipboard(const QString& id);
    Q_INVOKABLE void dragReceived(const QString& id);
    Q_INVOKABLE void dismiss(const QString& id);
    Q_INVOKABLE void clearFinished();
    Q_INVOKABLE void expandMarker(const QString& id);
    // ---- drag out of a remote window (desktop mode): the pointer left `windowRowId` with `buttons` held at the
    // given remote point (as mapToRemote gives it). The QDrag starts once core knows the files.
    Q_INVOKABLE void beginDragOut(const QString& windowRowId, qreal remoteX, qreal remoteY, int buttons);
    Q_INVOKABLE void dragOutButtonReleased();  // released before the local drag could start: nothing is dropped
    // ---- formatting for QML
    Q_INVOKABLE static QString sizeText(double bytes);
    Q_INVOKABLE static QString durationText(double ms);

    // Tests: replace QDrag::exec (returns the drop action) and the 300 ms speculative delay; no notify-send.
    void setDragExecutor(std::function<Qt::DropAction(QMimeData*)> exec) { m_dragExec = std::move(exec); }
    void setSpeculativeDelayMs(int ms) { m_specTimer.setInterval(ms); }
    void setDesktopNotifications(bool on) { m_osNotify = on; }
    // Desktop notifications go through this when set (freedesktop D-Bus, DesktopIntegration); else notify-send.
    void setDesktopNotifier(std::function<void(const QString& title, const QString& body)> f) {
        m_notifier = std::move(f);
    }
    void setMarkerTimings(int collapseMs, int removeMs) {
        m_collapseMs = collapseMs;
        m_removeMs = removeMs;
    }
    QVariantMap row(const QString& id) const { return m_byId.value(id); }

signals:
    void transfersChanged();
    void markersChanged();
    void markerKeysChanged();
    void hoverChanged();
    void confirmationChanged();
    void dragOutChanged();
    // Files arrived on this computer (paths of the top-level items); the tray / notification layer shows it.
    void filesReceived(const QString& id, const QStringList& paths, const QString& from);

private:
    struct Target {
        QString windowRow;  // remote window row id ("" for a tile)
        QString sessionId, endpointId, hostName, title;
        quint64 windowNumber = 0;
        bool crop = false, remoteDesktop = false;
        qreal rx = 0, ry = 0;  // crop origin (desktop pixels) of a cropped window
        QString tier, protocol;
        bool valid() const { return !sessionId.isEmpty(); }
    };
    struct Marker {
        QString id, windowId;
        qreal x = 0, y = 0;
        bool collapsed = false;
        qint64 settledAt = 0;  // ms since m_clock start when the transfer settled (0 = not yet)
    };
    Target resolve(const QVariantMap& target) const;
    QString markerWindowId(const Target& t) const;
    // Text of the badge: what dropping here would do, or why not ("" kind = refuse).
    QVariantMap describe(const Target& t, const QStringList& paths, bool relay) const;
    static QStringList localPaths(const QVariantList& urls, bool* allLocal);
    void rebuildRows();
    void rebuildMarkers();
    void tick();
    void onAnswer(const QString& tag, const QVariantMap& row, const QString& error);
    void onConfirmation(const QVariantMap& row);
    void startSpeculative();
    void cancelSpeculative();
    void startLocalDrag(const QVariantMap& row);
    Qt::DropAction executeLocalDrag(const QVariantMap& row, bool fromWindow);
    void finishDragOut(bool dropped);
    void notifyReceived(const QVariantMap& row);
    QString nextTag(const char* kind);

    ShellBackend* m_backend;
    QVariantList m_rows, m_markerRows;
    QStringList m_markerKeys;
    QHash<QString, QVariantMap> m_byId;  // backend rows by id
    QHash<QString, QString> m_lastState;
    QSet<QString> m_dismissed, m_notified;
    int m_activeCount = 0;
    double m_activeProgress = 0;
    QVariantMap m_hover, m_confirmation;
    QVariantList m_pasteUrls;
    QString m_pasteWindow, m_pasteSession;
    QHash<QString, Marker> m_markers;
    QElapsedTimer m_clock;
    QTimer m_specTimer, m_tickTimer;
    int m_collapseMs = 4000, m_removeMs = 8000;
    bool m_osNotify = true;
    std::function<void(const QString&, const QString&)> m_notifier;
    quint64 m_tagSeq = 0;

    // hover / speculative state
    struct Hover {
        Target target;
        QStringList paths;
        QString relaySource;
        QString specTag, specId;  // speculative request in flight / its transfer
        bool refused = false;
    } m_drag;
    // drops waiting for their (speculative) answer, by tag
    struct PendingDrop {
        Target target;
        QStringList paths;
        QString relaySource;
        int x = 0, y = 0;
        qreal mx = 0, my = 0;
    };
    QHash<QString, PendingDrop> m_pendingDrops;   // tag -> drop (answer creates the marker)
    QHash<QString, PendingDrop> m_dropAfterSpec;  // speculative tag -> drop to commit when its answer arrives
    // drag out
    struct DragOut {
        QString tag, id, text;
        bool released = false, started = false;
    } m_dragOut;
    std::function<Qt::DropAction(QMimeData*)> m_dragExec;
};
