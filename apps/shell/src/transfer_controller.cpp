#include "transfer_controller.h"

#include <QClipboard>
#include <QDesktopServices>
#include <QDrag>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QMimeData>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QProcess>
#include <QStandardPaths>
#include <QUrl>
#include <algorithm>
#include <utility>

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
constexpr const char* kTransferMime = "application/x-remotewm-transfer";

void setCopyUrls(QMimeData* mime, const QList<QUrl>& urls) {
    mime->setUrls(urls);
#ifdef _WIN32
    // Qt exports local URLs as CF_HDROP. Ask Explorer to copy, including on the same volume.
    mime->setData(S("application/x-qt-windows-mime;value=\"Preferred DropEffect\""), QByteArray::fromHex("01000000"));
#endif
}

bool finishedState(const QString& s) {
    return s == S("complete") || s == S("failed") || s == S("cancelled") || s == S("refused");
}
bool settledState(const QString& s) {
    return finishedState(s) || s == S("available");
}
}  // namespace

TransferController::TransferController(ShellBackend* backend, QObject* parent) : QObject(parent), m_backend(backend) {
    m_clock.start();
    m_specTimer.setSingleShot(true);
    m_specTimer.setInterval(300);  // ADR 0012: hover > ~300 ms starts the transfer ahead of the drop
    connect(&m_specTimer, &QTimer::timeout, this, &TransferController::startSpeculative);
    m_tickTimer.setInterval(250);
    connect(&m_tickTimer, &QTimer::timeout, this, &TransferController::tick);
    m_tickTimer.start();
    connect(m_backend, &ShellBackend::transfersChanged, this, &TransferController::rebuildRows);
    connect(m_backend, &ShellBackend::transferAnswer, this, &TransferController::onAnswer);
    connect(m_backend, &ShellBackend::transferConfirmationRequested, this, &TransferController::onConfirmation);
    connect(m_backend, &ShellBackend::shieldedChanged, this, [this] {
        if (m_backend->shielded()) {
            dragLeave();
            if (m_confirmation.value(S("filePaste")).toBool())
                confirm(m_confirmation.value(S("id")).toString(), false);
        }
    });
    rebuildRows();
}

TransferController::~TransferController() = default;

QString TransferController::nextTag(const char* kind) {
    return QString::fromLatin1(kind) + QString::number(++m_tagSeq);
}

// ---------------------------------------------------------------- formatting

QString TransferController::sizeText(double bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = std::max(0.0, bytes);
    int u = 0;
    while (v >= 1000.0 && u < 4) {
        v /= 1000.0;
        ++u;
    }
    if (u == 0)
        return QString::number(static_cast<qint64>(v)) + S(" B");
    return QString::number(v, 'f', v < 10 ? 1 : 0) + S(" ") + QString::fromLatin1(units[u]);
}

QString TransferController::durationText(double ms) {
    if (ms < 0)
        return {};
    const qint64 s = static_cast<qint64>((ms + 999) / 1000);
    if (s < 60)
        return QString::number(std::max<qint64>(1, s)) + S(" s");
    if (s < 3600)
        return QString::number(s / 60) + S(" min ") + QString::number(s % 60).rightJustified(2, QLatin1Char('0')) +
               S(" s");
    return QString::number(s / 3600) + S(" h ") + QString::number((s % 3600) / 60) + S(" min");
}

// ---------------------------------------------------------------- targets

TransferController::Target TransferController::resolve(const QVariantMap& target) const {
    Target t;
    const QString windowRow = target.value(S("windowId")).toString();
    if (!windowRow.isEmpty()) {
        const QVariantMap w = m_backend->remoteWindows()->byId(windowRow);
        if (w.isEmpty())
            return t;
        t.windowRow = windowRow;
        t.sessionId = w.value(S("sessionId")).toString();
        t.endpointId = w.value(S("endpointId")).toString();
        t.windowNumber = w.value(S("windowId")).toULongLong();
        t.title = w.value(S("title")).toString();
        t.remoteDesktop = w.value(S("remoteDesktop")).toBool() || t.windowNumber == 0;
        t.crop = w.value(S("pixelSource")).toString() == S("crop") && t.windowNumber != 0;
        t.rx = w.value(S("rx")).toDouble();
        t.ry = w.value(S("ry")).toDouble();
    } else {
        t.sessionId = target.value(S("sessionId")).toString();
        t.endpointId = target.value(S("endpointId")).toString();
        t.remoteDesktop = true;
    }
    const QVariantMap ep = m_backend->endpointsById().value(t.endpointId).toMap();
    t.hostName = ep.value(S("name")).toString();
    if (t.hostName.isEmpty())
        t.hostName = S("the endpoint");
    t.tier = ep.value(S("tier")).toString();
    t.protocol = ep.value(S("protocol")).toString().toUpper();
    if (t.sessionId.isEmpty())
        t.sessionId = ep.value(S("sessionId")).toString();
    return t;
}

QString TransferController::markerWindowId(const Target& t) const {
    return t.windowRow.isEmpty() ? S("tile:") + t.sessionId : t.windowRow;
}

QStringList TransferController::localPaths(const QVariantList& urls, bool* allLocal) {
    QStringList out;
    bool local = !urls.isEmpty();
    for (const QVariant& v : urls) {
        const QUrl u = v.toUrl().isValid() ? v.toUrl() : QUrl(v.toString());
        if (!u.isLocalFile()) {
            local = false;
            continue;
        }
        const QString p = u.toLocalFile();
        if (!p.isEmpty() && QFileInfo(p).isAbsolute())
            out.push_back(p);
        else
            local = false;
    }
    if (allLocal)
        *allLocal = local;
    return out;
}

QVariantMap TransferController::describe(const Target& t, const QStringList& paths, bool relay) const {
    QVariantMap d{{S("kind"), S("refuse")}, {S("progress"), -1}};
    int count = relay ? 0 : static_cast<int>(paths.size());
    double bytes = 0;
    bool folders = false;
    for (const QString& p : paths) {
        const QFileInfo fi(p);
        if (fi.isDir())
            folders = true;
        else
            bytes += static_cast<double>(fi.size());
    }
    if (relay)
        if (const QVariantMap src = m_byId.value(m_drag.relaySource); !src.isEmpty()) {
            count = src.value(S("files")).toInt();
            bytes = src.value(S("totalBytes")).toDouble();
        }
    QString what = count == 1 && !folders ? QFileInfo(paths.value(0)).fileName()
                                          : QString::number(count) + (count == 1 ? S(" item") : S(" items"));
    if (relay)
        what = QString::number(count) + (count == 1 ? S(" file") : S(" files"));
    d.insert(S("count"), count);
    d.insert(S("sizeText"), folders ? (bytes > 0 ? sizeText(bytes) + S(" + folders") : S("folders")) : sizeText(bytes));
    d.insert(S("detail"), what + S(" · ") + d.value(S("sizeText")).toString());
    if (!t.valid()) {
        d.insert(S("text"), S("Not connected"));
        return d;
    }
    if (!m_backend->transfersSupported()) {
        d.insert(S("text"), S("File transfer is not available"));
        return d;
    }
    if (m_backend->shielded()) {
        d.insert(S("text"), S("Blocked: the shield is up"));
        return d;
    }
    if (!relay && paths.isEmpty()) {
        d.insert(S("text"), S("Only local files can be dropped"));
        return d;
    }
    const bool agent = t.tier == S("remotewm_host");
    if (!agent && (t.tier == S("agentless_vnc") || t.protocol.contains(S("VNC")) || t.protocol == S("RFB"))) {
        d.insert(S("text"), S("Not supported: VNC"));
        return d;
    }
    if (agent || t.tier.isEmpty()) {
        d.insert(S("kind"), S("drop"));
        d.insert(S("text"),
                 S("Drop on ") + t.hostName + (t.title.isEmpty() || t.remoteDesktop ? QString() : S(" — ") + t.title));
    } else if (t.tier == S("agentless_rdp_remoteapp") && !t.remoteDesktop) {
        d.insert(S("kind"), S("paste"));
        d.insert(S("text"), S("Paste into ") + (t.title.isEmpty() ? t.hostName : t.title) + S(" (RemoteApp)"));
    } else {
        d.insert(S("kind"), S("paste"));
        d.insert(S("text"), S("Paste into ") + t.hostName + S(" (Remote Desktop)"));
    }
    return d;
}

// ---------------------------------------------------------------- hover and drop

QVariantMap TransferController::dragEnter(const QVariantMap& target, const QVariantList& urls,
                                          const QStringList& formats, qreal sceneX, qreal sceneY,
                                          const QString& sourceTransfer) {
    Q_UNUSED(formats);
    const Target t = resolve(target);
    if (m_drag.target.valid() && (m_drag.target.windowRow != t.windowRow || m_drag.target.sessionId != t.sessionId))
        cancelSpeculative();
    bool allLocal = false;
    m_drag.target = t;
    // Dragged out of a window of this same endpoint and back onto it: not a relay, a plain drop of the staged copy.
    m_drag.relaySource =
        m_byId.value(sourceTransfer).value(S("sourceSessionId")).toString() == t.sessionId ? QString() : sourceTransfer;
    const QString relaySource = m_drag.relaySource;
    m_drag.paths = localPaths(urls, &allLocal);
    if (!allLocal && relaySource.isEmpty())
        m_drag.paths.clear();  // a drag with remote URLs is refused as a whole
    const bool relay = !relaySource.isEmpty();
    QVariantMap d = describe(t, m_drag.paths, relay);
    m_drag.refused = d.value(S("kind")).toString() == S("refuse");
    d.insert(S("active"), true);
    d.insert(S("windowId"), markerWindowId(t));
    d.insert(S("sceneX"), sceneX);
    d.insert(S("sceneY"), sceneY);
    m_hover = d;
    emit hoverChanged();
    // Speculative start: tier 1 agents only (an RDP clipboard announce would replace the remote clipboard).
    if (!m_drag.refused && !relay && t.tier == S("remotewm_host") && m_drag.specId.isEmpty() &&
        m_drag.specTag.isEmpty())
        m_specTimer.start();
    return d;
}

void TransferController::dragMove(qreal sceneX, qreal sceneY) {
    if (!m_hover.value(S("active")).toBool())
        return;
    m_hover.insert(S("sceneX"), sceneX);
    m_hover.insert(S("sceneY"), sceneY);
    emit hoverChanged();
}

void TransferController::dragLeave() {
    m_specTimer.stop();
    cancelSpeculative();
    m_drag = Hover{};
    if (!m_hover.isEmpty()) {
        m_hover.clear();
        emit hoverChanged();
    }
}

void TransferController::startSpeculative() {
    if (!m_drag.target.valid() || m_drag.refused || m_drag.paths.isEmpty() || !m_drag.specTag.isEmpty() ||
        !m_drag.specId.isEmpty())
        return;
    m_drag.specTag = nextTag("spec");
    QVariantMap req{{S("paths"), m_drag.paths},
                    {S("sessionId"), m_drag.target.sessionId},
                    {S("windowId"), m_drag.target.windowNumber},
                    {S("speculative"), true}};
    m_backend->startTransfer(req, m_drag.specTag);
}

void TransferController::cancelSpeculative() {
    m_specTimer.stop();
    if (!m_drag.specId.isEmpty())
        m_backend->cancelTransfer(m_drag.specId);
    // An answer still in flight is cancelled when it arrives (onAnswer: tag no longer current).
    m_drag.specId.clear();
    m_drag.specTag.clear();
}

bool TransferController::drop(const QVariantMap& target, const QVariantList& urls, qreal remoteX, qreal remoteY,
                              qreal markerX, qreal markerY, const QString& sourceTransferIn) {
    const Target t = resolve(target);
    // Back onto the endpoint it came from: drop the staged copy like any local files (see dragEnter).
    const QString sourceTransfer = m_byId.value(sourceTransferIn).value(S("sourceSessionId")).toString() == t.sessionId
                                       ? QString()
                                       : sourceTransferIn;
    bool allLocal = false;
    QStringList paths = localPaths(urls, &allLocal);
    if (!allLocal && sourceTransfer.isEmpty())
        paths.clear();
    const QVariantMap d = describe(t, paths, !sourceTransfer.isEmpty());
    m_specTimer.stop();
    if (d.value(S("kind")).toString() == S("refuse")) {
        emit m_backend->notification(S("warn"), S("Drop refused"), d.value(S("text")).toString());
        dragLeave();
        return false;
    }
    PendingDrop pd;
    pd.target = t;
    pd.paths = paths;
    pd.relaySource = sourceTransfer;
    // Window-local remote pixels: a cropped window gets the desktop point minus its origin; a remote desktop
    // (window 0) keeps desktop pixels.
    pd.x = static_cast<int>(std::lround(remoteX - (t.crop ? t.rx : 0)));
    pd.y = static_cast<int>(std::lround(remoteY - (t.crop ? t.ry : 0)));
    pd.mx = markerX;
    pd.my = markerY;
    const bool sameSpec = m_drag.target.sessionId == t.sessionId && m_drag.target.windowRow == t.windowRow;
    QVariantMap req{{S("sessionId"), t.sessionId},
                    {S("windowId"), t.windowNumber},
                    {S("x"), pd.x},
                    {S("y"), pd.y},
                    {S("drop"), true}};
    if (!sourceTransfer.isEmpty())
        req.insert(S("sourceTransferId"), sourceTransfer);
    else
        req.insert(S("paths"), paths);
    if (sameSpec && !m_drag.specTag.isEmpty() && m_drag.specId.isEmpty()) {
        m_dropAfterSpec.insert(m_drag.specTag, pd);  // commit once the speculative transfer exists
    } else {
        if (sameSpec && !m_drag.specId.isEmpty())
            req.insert(S("transferId"), m_drag.specId);
        const QString tag = nextTag("drop");
        m_pendingDrops.insert(tag, pd);
        m_backend->startTransfer(req, tag);
    }
    // The drag is over; a committed speculative transfer must not be cancelled now.
    m_drag = Hover{};
    m_hover.clear();
    emit hoverChanged();
    return true;
}

void TransferController::onAnswer(const QString& tag, const QVariantMap& row, const QString& error) {
    const QString id = row.value(S("id")).toString();
    if (tag.startsWith(S("spec"))) {
        if (m_dropAfterSpec.contains(tag)) {
            PendingDrop pd = m_dropAfterSpec.take(tag);
            QVariantMap req{{S("sessionId"), pd.target.sessionId},
                            {S("windowId"), pd.target.windowNumber},
                            {S("x"), pd.x},
                            {S("y"), pd.y},
                            {S("drop"), true}};
            if (error.isEmpty())
                req.insert(S("transferId"), id);
            else
                req.insert(S("paths"), pd.paths);
            const QString t = nextTag("drop");
            m_pendingDrops.insert(t, pd);
            m_backend->startTransfer(req, t);
            return;
        }
        if (tag == m_drag.specTag) {
            m_drag.specId = id;
            if (!error.isEmpty())
                m_drag.specTag.clear();
        } else if (!id.isEmpty()) {
            m_backend->cancelTransfer(id);  // the pointer left before the speculative transfer existed
        }
        return;
    }
    if (m_pendingDrops.contains(tag)) {
        const PendingDrop pd = m_pendingDrops.take(tag);
        if (!error.isEmpty() || id.isEmpty()) {
            emit m_backend->notification(S("warn"), S("Drop failed"), error);
            return;
        }
        Marker m;
        m.id = id;
        m.windowId = markerWindowId(pd.target);
        m.x = pd.mx;
        m.y = pd.my;
        m_markers.insert(id, m);
        m_dismissed.remove(id);
        rebuildRows();
        return;
    }
    if (tag == m_dragOut.tag) {
        if (!error.isEmpty() || id.isEmpty()) {
            m_dragOut = DragOut{};
            emit dragOutChanged();
            // A pointer that merely left the window with a button held (a text selection) is no drag: say nothing.
            if (!error.contains(S("No drag"), Qt::CaseInsensitive))
                emit m_backend->notification(S("warn"), S("Drag out"), error);
            return;
        }
        m_dragOut.id = id;
        m_dragOut.text = S("Fetching ") + row.value(S("files")).toString() + S(" file(s) from ") +
                         row.value(S("sourceName")).toString() + S("…");
        emit dragOutChanged();
        if (m_dragOut.released) {
            finishDragOut(false);
            return;
        }
        if (!row.value(S("localPaths")).toStringList().isEmpty())
            QTimer::singleShot(0, this, [this, row] { startLocalDrag(row); });
    }
}

void TransferController::onConfirmation(const QVariantMap& row) {
    m_pasteUrls.clear();
    m_confirmation = row;
    emit confirmationChanged();
}

// ---------------------------------------------------------------- tray actions

void TransferController::cancel(const QString& id) {
    m_backend->cancelTransfer(id);
}

bool TransferController::offerFilePaste(const QString& window) {
    if (m_backend->shielded() || !supported())
        return false;
    const auto* mime = QGuiApplication::clipboard()->mimeData();
    if (!mime || !mime->hasUrls())
        return false;
    QVariantList urls;
    for (const auto& u : mime->urls()) {
        if (!u.isLocalFile())
            return false;
        if (!u.host().isEmpty() || u.toLocalFile().startsWith(S("//")) || urls.size() >= 256) {
            emit m_backend->notification(S("warn"), S("File paste"), S("Select up to 256 local items."));
            return true;
        }
        urls.append(u);
    }
    if (urls.isEmpty())
        return false;
    if (!m_confirmation.isEmpty())
        return true;
    const auto t = resolve({{S("windowId"), window}});
    if (!t.valid())
        return true;
    const auto id = nextTag("file-paste");
    m_pasteUrls = urls;
    m_pasteWindow = window;
    m_pasteSession = t.sessionId;
    m_confirmation = {{S("id"), id},
                      {S("filePaste"), true},
                      {S("files"), urls.size()},
                      {S("sourceName"), S("This computer")},
                      {S("sourceZone"), S("local")},
                      {S("targetName"), t.hostName},
                      {S("targetZone"), m_backend->endpoint(t.endpointId).value(S("trustZone"))}};
    emit confirmationChanged();
    QTimer::singleShot(60000, this, [this, id] {
        if (m_confirmation.value(S("id")) == id)
            confirm(id, false);
    });
    return true;
}

void TransferController::confirm(const QString& id, bool allow) {
    if (m_confirmation.value(S("filePaste")).toBool() && m_confirmation.value(S("id")) == id) {
        const auto urls = std::exchange(m_pasteUrls, {});
        const auto window = m_pasteWindow;
        const auto session = m_pasteSession;
        m_confirmation.clear();
        emit confirmationChanged();
        if (!allow || m_backend->shielded())
            return;
        const auto row = m_backend->remoteWindows()->byId(window);
        const QVariantMap target{{S("windowId"), window}};
        const auto t = resolve(target);
        QVariantList current;
        if (const auto* mime = QGuiApplication::clipboard()->mimeData())
            for (const auto& url : mime->urls())
                current.append(url);
        if (!t.valid() || t.sessionId != session || urls.isEmpty() || current != urls ||
            !m_backend->endpoint(t.endpointId).value(S("hostClipboardReady")).toBool()) {
            emit m_backend->notification(S("warn"), S("File paste"),
                                         S("Clipboard or destination changed. Paste again."));
            return;
        }
        // Use the regular drop path including its separate trust-zone checks and progress UI.
        drop(target, urls, (t.crop ? t.rx : 0) + row.value(S("sw")).toDouble() / 2,
             (t.crop ? t.ry : 0) + row.value(S("sh")).toDouble() / 2, 24, 24);
        return;
    }
    m_backend->confirmTransfer(id, allow);
    if (m_confirmation.value(S("id")).toString() == id) {
        m_confirmation.clear();
        emit confirmationChanged();
    }
}

void TransferController::review(const QString& id) {
    const QVariantMap r = m_byId.value(id);
    if (r.value(S("state")).toString() != S("awaiting_confirmation"))
        return;
    m_dismissed.remove(id);
    m_confirmation = r;
    emit confirmationChanged();
}

void TransferController::accept(const QString& id) {
    m_backend->startTransfer(QVariantMap{{S("transferId"), id}}, nextTag("accept"));
}

void TransferController::showInFolder(const QString& id) {
    const QVariantMap r = m_byId.value(id);
    const QString dir = r.value(S("stagingDir")).toString();
    if (!dir.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

void TransferController::copyToClipboard(const QString& id) {
    const auto row = m_byId.value(id);
    if (m_backend->shielded() || row.value(S("state")) != S("complete") ||
        row.value(S("direction")) != S("from_remote"))
        return;
    const QStringList paths = row.value(S("localPaths")).toStringList();
    if (paths.isEmpty() || !qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
        return;
    auto* mime = new QMimeData;
    QList<QUrl> urls;
    QByteArray gnome("copy");
    for (const QString& p : paths) {
        urls.push_back(QUrl::fromLocalFile(p));
        gnome += "\n" + QUrl::fromLocalFile(p).toEncoded();
    }
    setCopyUrls(mime, urls);
    mime->setData(S("x-special/gnome-copied-files"), gnome);  // file managers paste these as files
    mime->setText(paths.join(QLatin1Char('\n')));
    QGuiApplication::clipboard()->setMimeData(mime);
}

void TransferController::dismiss(const QString& id) {
    m_dismissed.insert(id);
    m_markers.remove(id);
    if (m_confirmation.value(S("id")).toString() == id) {
        m_confirmation.clear();
        emit confirmationChanged();
    }
    rebuildRows();
}

void TransferController::clearFinished() {
    for (const QVariant& v : m_backend->transferRows()) {
        const QVariantMap r = v.toMap();
        if (!r.value(S("active")).toBool())
            dismiss(r.value(S("id")).toString());
    }
}

void TransferController::expandMarker(const QString& id) {
    auto it = m_markers.find(id);
    if (it == m_markers.end())
        return;
    it->collapsed = false;
    it->settledAt = m_clock.elapsed();
    rebuildMarkers();
}

// ---------------------------------------------------------------- drag out

void TransferController::beginDragOut(const QString& windowRowId, qreal remoteX, qreal remoteY, int buttons) {
    if (dragOutActive() || !m_backend->transfersSupported() || m_backend->shielded())
        return;
    const Target t = resolve(QVariantMap{{S("windowId"), windowRowId}});
    if (!t.valid() || t.windowNumber == 0 || t.tier != S("remotewm_host"))
        return;  // tier 1 agents only (ADR 0012)
    const int x = static_cast<int>(std::lround(remoteX - (t.crop ? t.rx : 0)));
    const int y = static_cast<int>(std::lround(remoteY - (t.crop ? t.ry : 0)));
    m_dragOut = DragOut{};
    m_dragOut.tag = nextTag("out");
    m_dragOut.text = S("Catching the drag on ") + t.hostName + S("…");
    emit dragOutChanged();
    m_backend->dragOut(t.sessionId, t.windowNumber, x, y, buttons, m_dragOut.tag);
}

void TransferController::dragOutButtonReleased() {
    if (!dragOutActive() || m_dragOut.started)
        return;
    m_dragOut.released = true;
    if (!m_dragOut.id.isEmpty())
        finishDragOut(false);
}

void TransferController::startLocalDrag(const QVariantMap& row) {
    if (m_dragOut.started || m_dragOut.id != row.value(S("id")).toString())
        return;
    if (m_dragOut.released) {
        finishDragOut(false);
        return;
    }
    if (m_backend->shielded()) {
        finishDragOut(false);
        return;
    }
#ifdef _WIN32
    // A file manager can read a CF_HDROP path immediately. Never expose a partly staged file.
    if (row.value(S("state")) != S("complete"))
        return;
#endif
    m_dragOut.started = true;
    finishDragOut(executeLocalDrag(row, true) != Qt::IgnoreAction);
}

void TransferController::dragReceived(const QString& id) {
    const auto row = m_byId.value(id);
    if (dragOutActive() || m_backend->shielded() || row.value(S("state")) != S("complete") ||
        row.value(S("direction")) != S("from_remote"))
        return;
    const auto paths = row.value(S("localPaths")).toStringList();
    if (paths.isEmpty() || std::any_of(paths.begin(), paths.end(), [](const QString& p) {
            return !QFileInfo(p).isAbsolute() || !QFileInfo::exists(p);
        }))
        return;
    executeLocalDrag(row, false);
}

Qt::DropAction TransferController::executeLocalDrag(const QVariantMap& row, bool fromWindow) {
    auto* mime = new QMimeData;
    QList<QUrl> urls;
    for (const QString& p : row.value(S("localPaths")).toStringList())
        urls.push_back(QUrl::fromLocalFile(p));
    setCopyUrls(mime, urls);
    if (fromWindow)
        mime->setData(QString::fromLatin1(kTransferMime), row.value(S("id")).toString().toLatin1());
    Qt::DropAction action = Qt::IgnoreAction;
    if (m_dragExec) {
        action = m_dragExec(mime);
        delete mime;
    } else {
        auto* drag = new QDrag(this);
        drag->setMimeData(mime);
        // Drag image: a small card "N files from <host>" in the shell's palette.
        const int files = row.value(S("files")).toInt();
        const QString text =
            (files == 1 ? QFileInfo(urls.value(0).toLocalFile()).fileName() : QString::number(files) + S(" files")) +
            S("  ·  from ") + row.value(S("sourceName")).toString();
        QFont f;
        f.setPixelSize(13);
        f.setBold(true);
        const int w = std::min(420, QFontMetrics(f).horizontalAdvance(text) + 46);
        QPixmap pm(w, 34);
        pm.fill(Qt::transparent);
        {
            QPainter p(&pm);
            p.setRenderHint(QPainter::Antialiasing);
            QPainterPath path;
            path.addRoundedRect(QRectF(0.5, 0.5, w - 1, 33), 9, 9);
            p.fillPath(path, QColor(0x15, 0x1A, 0x21, 235));
            p.setPen(QColor(0x2F, 0x8F, 0xD6));
            p.drawPath(path);
            p.setBrush(QColor(0x2F, 0x8F, 0xD6));
            p.setPen(Qt::NoPen);
            p.drawRoundedRect(QRectF(10, 9, 14, 16), 2, 2);
            p.setPen(QColor(0xE8, 0xEC, 0xF1));
            p.setFont(f);
            p.drawText(QRectF(32, 0, w - 38, 34), Qt::AlignVCenter | Qt::AlignLeft,
                       QFontMetrics(f).elidedText(text, Qt::ElideMiddle, w - 40));
        }
        drag->setPixmap(pm);
        drag->setHotSpot(QPoint(-14, 40));  // the card sits above-right of the pointer; the badge goes below it
        if (fromWindow) {
            m_dragOut.text = S("Dragging ") + text;
            emit dragOutChanged();
        }
        action = drag->exec(Qt::CopyAction, Qt::CopyAction);
    }
    return action;
}

void TransferController::finishDragOut(bool dropped) {
    const QString id = m_dragOut.id;
    if (!id.isEmpty())
        m_backend->endDragOut(id, dropped);
    m_dragOut = DragOut{};
    emit dragOutChanged();
    if (!dropped)
        m_notified.insert(id);  // declined: nothing arrived anywhere
    QTimer::singleShot(0, this,
                       &TransferController::rebuildRows);  // a completed drag-out is announced now (unless relayed)
}

// ---------------------------------------------------------------- rows, markers, notifications

void TransferController::notifyReceived(const QVariantMap& r) {
    const QString id = r.value(S("id")).toString();
    const QStringList paths = r.value(S("localPaths")).toStringList();
    if (paths.isEmpty())
        return;
    emit filesReceived(id, paths, r.value(S("sourceName")).toString());
    const bool clipboardIn = r.value(S("mechanism")).toString() == S("rdp_clipboard_in");
    if (clipboardIn)
        copyToClipboard(id);  // "copy on Windows, paste here": the files are on this computer's clipboard now
    if (!m_osNotify)
        return;
    const QString notifySend = m_notifier ? QString() : QStandardPaths::findExecutable(S("notify-send"));
    if (!m_notifier && notifySend.isEmpty())
        return;
    const int files = r.value(S("files")).toInt();
    const QString title = S("Received ") + QString::number(files) + (files == 1 ? S(" file") : S(" files")) +
                          S(" from ") + r.value(S("sourceName")).toString();
    const QString body = sizeText(r.value(S("totalBytes")).toDouble()) + S(" in ") +
                         r.value(S("stagingDir")).toString() +
                         (clipboardIn ? S("\nOn the clipboard: paste them anywhere.") : QString());
    if (m_notifier)
        m_notifier(title, body);
    else
        QProcess::startDetached(notifySend,
                                {S("--app-name=Remote Workspace"), S("--icon=folder-download"), title, body});
}

void TransferController::rebuildRows() {
    const QVariantList rows = m_backend->transferRows();
    m_byId.clear();
    QVariantList out;
    int active = 0;
    double done = 0, total = 0;
    for (const QVariant& v : rows) {
        QVariantMap r = v.toMap();
        const QString id = r.value(S("id")).toString();
        const QString state = r.value(S("state")).toString();
        m_byId.insert(id, r);
        const QString was = m_lastState.value(id);
        m_lastState.insert(id, state);
        if (was.isEmpty() && finishedState(state))
            m_notified.insert(id);  // known from before (reload): not news
        // Transitions: files arrived here; the drag-out manifest is known; a confirmation was answered elsewhere.
        // (a drag-out is announced once its drag ended: the drop may still go to another remote window = a relay)
        if (state == S("complete") && r.value(S("direction")).toString() == S("from_remote") && id != m_dragOut.id &&
            !m_notified.contains(id) && !r.value(S("stateDetail")).toString().startsWith(S("Relayed"))) {
            m_notified.insert(id);
            // A drag-out dropped on another remote window is a relay: no "received" notice for it.
            bool relayed = false;
            for (const QVariant& o : rows)
                relayed = relayed || o.toMap().value(S("sourceTransferId")).toString() == id;
            if (!relayed)
                notifyReceived(r);
        }
        if (id == m_dragOut.id && !m_dragOut.started && !r.value(S("localPaths")).toStringList().isEmpty())
            QTimer::singleShot(0, this, [this, r] { startLocalDrag(r); });
        // A drag-out that failed before the local drag started: end the remote drag (declined) and forget it.
        // (Complete is fine: the files are all here, the local drag still starts.)
        if (id == m_dragOut.id && finishedState(state) && state != S("complete") && !m_dragOut.started) {
            m_backend->endDragOut(id, false);
            m_dragOut = DragOut{};
            emit dragOutChanged();
        }
        if (m_confirmation.value(S("id")).toString() == id && state != S("awaiting_confirmation")) {
            m_confirmation.clear();
            emit confirmationChanged();
        }
        if (state == S("awaiting_confirmation") && m_confirmation.isEmpty() && !m_dismissed.contains(id)) {
            m_confirmation = r;
            emit confirmationChanged();
        }
        const bool fin = finishedState(state);
        if (!fin && state != S("offered") && state != S("speculative")) {
            ++active;
            done += r.value(S("bytesDone")).toDouble();
            total += r.value(S("totalBytes")).toDouble();
        }
        // Speculative hovers stay out of the tray (they are the cursor badge's business), also once the hover ended.
        if (state == S("speculative") || m_dismissed.contains(id) ||
            (state == S("cancelled") && r.value(S("wasSpeculative")).toBool())) {
            if (id == m_drag.specId && total >= 0) {
                const double t = r.value(S("totalBytes")).toDouble();
                m_hover.insert(S("progress"), t > 0 ? r.value(S("bytesDone")).toDouble() / t : 1.0);
                emit hoverChanged();
            }
            continue;
        }
        const int files = r.value(S("files")).toInt(), dirs = r.value(S("directories")).toInt();
        const int top = r.value(S("topLevel")).toInt();
        const QString first = r.value(S("firstName")).toString();
        // "report.pdf", "album (12 files)", "report.pdf and 2 more", else "N files".
        QString title = QString::number(files) + (files == 1 ? S(" file") : S(" files"));
        if (!first.isEmpty() && top == 1)
            title = dirs > 0 ? first + S(" (") + title + S(")") : first;
        else if (!first.isEmpty() && top > 1)
            title = first + S(" and ") + QString::number(top - 1) + S(" more");
        else if (!first.isEmpty() && files == 1 && dirs == 0)
            title = first;
        r.insert(S("title"), title);
        r.insert(S("route"), r.value(S("sourceName")).toString() + S("  →  ") + r.value(S("targetName")).toString());
        r.insert(S("sizeText"), sizeText(r.value(S("totalBytes")).toDouble()));
        r.insert(S("progressText"), sizeText(r.value(S("bytesDone")).toDouble()) + S(" of ") +
                                        sizeText(r.value(S("totalBytes")).toDouble()));
        r.insert(S("rateText"),
                 r.value(S("rate")).toDouble() > 0 ? sizeText(r.value(S("rate")).toDouble()) + S("/s") : QString());
        const double eta = r.value(S("etaMs")).toDouble();
        r.insert(S("etaText"), eta > 0 && !fin ? durationText(eta) + S(" left") : QString());
        r.insert(S("icon"), dirs > 0 ? S("folder") : files > 1 ? S("stack") : S("file"));
        r.insert(S("finished"), fin);
        r.insert(S("tone"), state == S("complete") || state == S("available")                ? S("ok")
                            : state == S("failed") || state == S("refused")                  ? S("error")
                            : state == S("cancelled") || state == S("awaiting_confirmation") ? S("warn")
                                                                                             : S("info"));
        r.insert(S("canCancel"), !fin && state != S("offered"));
        r.insert(S("canAccept"), state == S("offered"));
        const bool here = r.value(S("direction")).toString() == S("from_remote") && state == S("complete") &&
                          !r.value(S("localPaths")).toStringList().isEmpty();
        r.insert(S("canShow"), here);
        r.insert(S("canCopy"), here);
        r.insert(S("headline"), fin && !r.value(S("errorText")).toString().isEmpty() && state != S("complete")
                                    ? r.value(S("errorText"))
                                    : r.value(S("stateDetail")));
        out.push_back(r);
    }
    std::reverse(out.begin(), out.end());  // newest first
    m_rows = out;
    m_activeCount = active;
    m_activeProgress = total > 0 ? done / total : 0;
    emit transfersChanged();
    rebuildMarkers();
}

QVariantMap TransferController::marker(const QString& id) const {
    for (const QVariant& v : m_markerRows)
        if (v.toMap().value(S("id")).toString() == id)
            return v.toMap();
    return {};
}

void TransferController::rebuildMarkers() {
    QVariantList out;
    QStringList keys;
    for (auto it = m_markers.begin(); it != m_markers.end(); ++it) {
        QVariantMap r;
        for (const QVariant& v : m_rows)
            if (v.toMap().value(S("id")).toString() == it->id)
                r = v.toMap();
        if (r.isEmpty()) {
            r = m_byId.value(it->id);
            if (r.isEmpty())
                continue;
        }
        r.insert(S("windowId"), it->windowId);
        r.insert(S("mx"), it->x);
        r.insert(S("my"), it->y);
        r.insert(S("collapsed"), it->collapsed);
        out.push_back(r);
        keys.push_back(it->windowId + QLatin1Char('|') + it->id);
    }
    m_markerRows = out;
    emit markersChanged();
    if (keys != m_markerKeys) {
        m_markerKeys = keys;
        emit markerKeysChanged();
    }
}

void TransferController::tick() {
    bool changed = false;
    const qint64 now = m_clock.elapsed();
    for (auto it = m_markers.begin(); it != m_markers.end();) {
        const QString state = m_byId.value(it->id).value(S("state")).toString();
        if (state.isEmpty() && !m_byId.contains(it->id)) {  // the transfer is gone
            it = m_markers.erase(it);
            changed = true;
            continue;
        }
        if (settledState(state) && it->settledAt == 0)
            it->settledAt = now;
        const bool ok = state == S("complete") || state == S("available");
        if (it->settledAt && !it->collapsed && now - it->settledAt > m_collapseMs) {
            it->collapsed = true;  // collapses to a chip (error chips keep their reason)
            changed = true;
        }
        if (it->settledAt && (state == S("complete") || state == S("cancelled")) && now - it->settledAt > m_removeMs) {
            it = m_markers.erase(it);
            changed = true;
            continue;
        }
        Q_UNUSED(ok);
        ++it;
    }
    if (changed)
        rebuildMarkers();
}
