#include "open_with.h"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QVBoxLayout>

#include "remotewm/base/web_link.h"
#include "shell_backend.h"
#include "transfer_controller.h"

namespace {
using namespace Qt::StringLiterals;

bool acceptable(const QUrl& url) {
    if (!url.isValid() || url.toEncoded().size() > 4096)
        return false;
    if (!url.isLocalFile())
        return remotewm::validWebLink(url.toEncoded().toStdString());
    const auto path = QDir::fromNativeSeparators(url.toLocalFile());
    static const QRegularExpression controls(u"[\\p{Cc}\\p{Cf}]"_s);
    if (!url.authority().isEmpty() || url.hasQuery() || url.hasFragment() || path.startsWith(u"//"_s) ||
        path.contains(u'\\') || controls.match(path).hasMatch())
        return false;
#ifdef _WIN32
    return path.size() > 3 && path.at(0).isLetter() && path.mid(1, 2) == u":/"_s && !path.mid(2).contains(u':');
#else
    return path.startsWith(u'/');
#endif
}

// Preserve the session and window identities even when the live model changes order.
QVariantList destinations(ShellBackend& backend, bool file) {
    QVariantList result;
    if (backend.shielded() || (file && !backend.transfersSupported()))
        return result;
    for (const auto& ep : backend.endpoints()->rows()) {
        const auto session = ep.value(u"sessionId"_s).toString();
        if (session.isEmpty() || !ep.value(u"acceptsInput"_s).toBool())
            continue;
        const auto name = ep.value(u"name"_s).toString() + u" · "_s + ep.value(u"alias"_s).toString();
        if (!file) {
            if (ep.value(u"webLinksReady"_s).toBool())
                result.append(QVariantMap{{u"name"_s, name}, {u"session"_s, session}});
            continue;
        }
        if (ep.value(u"tier"_s) != u"remotewm_host"_s)
            continue;
        for (const auto& w : backend.remoteWindows()->rows()) {
            if (w.value(u"sessionId"_s) != session || w.value(u"popup"_s).toBool() || w.value(u"viewOnly"_s).toBool() ||
                !w.value(u"windowId"_s).toULongLong())
                continue;
            result.append(QVariantMap{{u"name"_s, name + u" — "_s + w.value(u"title"_s).toString()},
                                      {u"session"_s, session},
                                      {u"window"_s, w.value(u"id"_s)}});
        }
    }
    return result;
}
}  // namespace

OpenWith::OpenWith(ShellBackend& backend, TransferController& transfers) : backend_(backend), transfers_(transfers) {}
OpenWith::~OpenWith() {
    delete dialog_.data();
}

QString OpenWith::commandFor(const QString& argument) {
    if (argument.size() > 4096 || argument.isEmpty())
        return {};
    const auto url = QDir::isAbsolutePath(argument) ? QUrl::fromLocalFile(argument) : QUrl(argument, QUrl::StrictMode);
    if (!acceptable(url))
        return {};
    return u"open:"_s + QString::fromLatin1(url.toEncoded().toBase64(QByteArray::Base64UrlEncoding));
}

QUrl OpenWith::decode(const QString& command) {
    if (!command.startsWith(u"open:"_s) || command.size() > 5500)
        return {};
    const auto bytes = QByteArray::fromBase64(command.mid(5).toLatin1(),
                                              QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    const auto url = QUrl::fromEncoded(bytes, QUrl::StrictMode);
    return acceptable(url) ? url : QUrl{};
}

void OpenWith::present(const QString& command) {
    const auto url = decode(command);
    if (!url.isValid() || backend_.shielded())
        return;
    if (dialog_) {
        dialog_->raise();
        dialog_->activateWindow();
        emit backend_.notification(u"info"_s, u"Open with RemoteWM"_s, u"Finish the current request first."_s);
        return;
    }
    auto* dialog = new QDialog;
    dialog_ = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(u"Open with RemoteWM"_s);
    auto* layout = new QVBoxLayout(dialog);
    const bool file = url.isLocalFile();
    layout->addWidget(
        new QLabel(file ? u"Send a copy to a running application"_s : u"Open in a remote machine’s default browser"_s));
    auto* item = new QPlainTextEdit;
    item->setReadOnly(true);
    item->setPlainText(file ? url.toLocalFile() : QString::fromLatin1(url.toEncoded()));
    item->setMaximumHeight(item->fontMetrics().lineSpacing() * 5 + 12);
    layout->addWidget(item);
    auto* targets = new QComboBox;
    targets->setMinimumWidth(400);
    targets->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    targets->setPlaceholderText(u"Choose a destination…"_s);
    layout->addWidget(targets);
    auto* hint = new QLabel;
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    auto* send = buttons->addButton(file ? u"Send copy"_s : u"Open link"_s, QDialogButtonBox::ActionRole);
    send->setAutoDefault(false);
    buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(&backend_, &ShellBackend::shieldedChanged, dialog, &QDialog::reject);
    connect(targets, &QComboBox::currentIndexChanged, dialog, [send](int index) { send->setEnabled(index >= 0); });
    const auto refresh = [this, targets, hint, send, file] {
        const auto list = destinations(backend_, file);
        QVariantList previous;
        for (int i = 0; i < targets->count(); ++i)
            previous.append(targets->itemData(i));
        if (previous != list) {
            const auto selected = targets->currentData();
            targets->clear();
            for (const auto& row : list)
                targets->addItem(row.toMap().value(u"name"_s).toString(), row);
            targets->setCurrentIndex(static_cast<int>(list.indexOf(selected)));
        }
        send->setEnabled(targets->currentIndex() >= 0);
        hint->setText(file ? u"Choose a connected Host window that accepts file drops. Edits stay on that machine."_s
                           : u"On the Windows Host, allow web links in the RemoteWM tray menu."_s);
    };
    connect(&backend_, &ShellBackend::endpointsChanged, dialog, refresh);
    connect(backend_.remoteWindows(), &VariantListModel::countChanged, dialog, refresh);
    connect(backend_.remoteWindows(), &VariantListModel::dataChanged, dialog, refresh);
    connect(send, &QPushButton::clicked, dialog, [this, targets, url, file, dialog, hint, refresh] {
        const auto selected = targets->currentData().toMap();
        if (selected.isEmpty() || !destinations(backend_, file).contains(selected)) {
            refresh();
            return;
        }
        const auto session = selected.value(u"session"_s).toString();
        bool ok = false;
        if (file) {
            const QFileInfo info(url.toLocalFile());
            if (!info.isFile() || info.isSymLink() || !info.isReadable()) {
                hint->setText(u"Choose a readable local file. Folders and symbolic links cannot be sent here."_s);
                return;
            }
            const auto id = selected.value(u"window"_s).toString();
            const auto w = backend_.remoteWindows()->byId(id);
            if (w.value(u"sessionId"_s) != session)
                return;
            const qreal x = w.value(u"sx"_s).toDouble() + w.value(u"sw"_s).toDouble() / 2;
            const qreal y = w.value(u"sy"_s).toDouble() + w.value(u"sh"_s).toDouble() / 2;
            ok = transfers_.drop({{u"windowId"_s, id}}, {url}, x, y, 24, 24);
        } else {
            ok = backend_.openWebLink(session, url.toEncoded());
        }
        if (ok)
            dialog->accept();
        else
            hint->setText(u"Delivery failed. Check the connection and sharing permissions."_s);
    });
    refresh();
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}
