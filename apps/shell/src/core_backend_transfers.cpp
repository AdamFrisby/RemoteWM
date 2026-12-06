// CoreBackend: file drag and drop (ADR 0012 phase 2). Transfers live in core; the shell mirrors them as rows
// (transfer_changed events, ListTransfers after every (re)subscribe) and sends requests on behalf of
// TransferController. File bytes never pass through the shell: it names local paths, core opens them.
#include <QByteArray>
#include <QStringList>

#include "core_backend.h"
#include "remotewm/base/ids.h"

namespace v1 = remotewm::v1;

namespace {
QString S(const char* s) {
    return QString::fromLatin1(s);
}
QString Q(const std::string& s) {
    return QString::fromStdString(s);
}
QString uuidText(const std::string& bytes) {
    if (bytes.empty())
        return {};
    if (auto u = remotewm::Uuid::fromBytes(bytes))
        return Q(u->toString());
    return QString::fromLatin1(QByteArray::fromStdString(bytes).toHex());
}
std::string uuidBytes(const QString& text) {
    if (text.isEmpty())
        return {};
    if (auto u = remotewm::Uuid::parse(text.toStdString()))
        return u->toBytes();
    return QByteArray::fromHex(text.toLatin1()).toStdString();
}
std::string transferBytes(const QString& hex) {
    const QByteArray b = QByteArray::fromHex(hex.toLatin1());
    return b.size() == 16 ? b.toStdString() : std::string();
}
QString stateName(v1::TransferState s) {
    switch (s) {
        case v1::TRANSFER_STATE_AWAITING_CONFIRMATION:
            return S("awaiting_confirmation");
        case v1::TRANSFER_STATE_SPECULATIVE:
            return S("speculative");
        case v1::TRANSFER_STATE_PREPARING:
            return S("preparing");
        case v1::TRANSFER_STATE_TRANSFERRING:
            return S("transferring");
        case v1::TRANSFER_STATE_AVAILABLE:
            return S("available");
        case v1::TRANSFER_STATE_COMPLETE:
            return S("complete");
        case v1::TRANSFER_STATE_FAILED:
            return S("failed");
        case v1::TRANSFER_STATE_CANCELLED:
            return S("cancelled");
        case v1::TRANSFER_STATE_REFUSED:
            return S("refused");
        case v1::TRANSFER_STATE_OFFERED:
            return S("offered");
        default:
            return S("unknown");
    }
}
QString directionName(v1::TransferDirection d) {
    switch (d) {
        case v1::TRANSFER_DIRECTION_TO_REMOTE:
            return S("to_remote");
        case v1::TRANSFER_DIRECTION_FROM_REMOTE:
            return S("from_remote");
        case v1::TRANSFER_DIRECTION_RELAY:
            return S("relay");
        default:
            return S("unknown");
    }
}
QVariantMap rowOf(const v1::Transfer& t) {
    QStringList paths;
    for (const auto& p : t.local_paths())
        paths.push_back(Q(p));
    const auto st = t.state();
    const bool finished = st == v1::TRANSFER_STATE_COMPLETE || st == v1::TRANSFER_STATE_FAILED ||
                          st == v1::TRANSFER_STATE_CANCELLED || st == v1::TRANSFER_STATE_REFUSED;
    const double progress =
        st == v1::TRANSFER_STATE_COMPLETE ? 1.0
        : t.total_bytes() ? std::min(1.0, static_cast<double>(t.bytes_done()) / static_cast<double>(t.total_bytes()))
                          : 0.0;
    return {{S("id"), Q(t.id_hex())},
            {S("direction"), directionName(t.direction())},
            {S("sourceName"), Q(t.source().name())},
            {S("sourceEndpointId"), uuidText(t.source().endpoint_id())},
            {S("sourceSessionId"), uuidText(t.source().session_id())},
            {S("sourceWindowId"), static_cast<double>(t.source().window_id())},
            {S("sourceZone"), Q(t.source().zone())},
            {S("targetName"), Q(t.target().name())},
            {S("targetEndpointId"), uuidText(t.target().endpoint_id())},
            {S("targetSessionId"), uuidText(t.target().session_id())},
            {S("targetWindowId"), static_cast<double>(t.target().window_id())},
            {S("targetWindowTitle"), Q(t.target().window_title())},
            {S("targetZone"), Q(t.target().zone())},
            {S("targetTier"), Q(t.target().tier())},
            {S("mechanism"), Q(t.mechanism())},
            {S("files"), static_cast<int>(t.file_count())},
            {S("directories"), static_cast<int>(t.directory_count())},
            {S("totalBytes"), static_cast<double>(t.total_bytes())},
            {S("firstName"), Q(t.first_name())},
            {S("state"), stateName(st)},
            {S("stateDetail"), Q(t.state_detail())},
            {S("bytesDone"), static_cast<double>(t.bytes_done())},
            {S("filesDone"), static_cast<int>(t.files_done())},
            {S("rate"), static_cast<double>(t.rate_bytes_per_s())},
            {S("etaMs"), static_cast<double>(t.eta_ms())},
            {S("error"), Q(t.error())},
            {S("errorText"), Q(t.error_text())},
            {S("localPaths"), paths},
            {S("stagingDir"), Q(t.staging_dir())},
            {S("dropX"), t.drop_x()},
            {S("dropY"), t.drop_y()},
            {S("lazy"), t.lazy()},
            {S("autoPaste"), t.auto_paste()},
            {S("createdMs"), static_cast<double>(t.created_unix_ms())},
            {S("finishedMs"), static_cast<double>(t.finished_unix_ms())},
            {S("confirmationText"), Q(t.confirmation_text())},
            {S("sourceTransferId"), t.source_transfer_id().size() == 16
                                        ? QString::fromLatin1(QByteArray::fromStdString(t.source_transfer_id()).toHex())
                                        : QString()},
            {S("remoteReads"), static_cast<double>(t.remote_reads())},
            {S("topLevel"), static_cast<int>(t.top_level_count())},
            {S("wasSpeculative"), t.was_speculative()},
            {S("active"), !finished},
            {S("progress"), progress}};
}
}  // namespace

QVariantList CoreBackend::transferRows() const {
    QVariantList out;
    for (const auto& [id, row] : m_transfers)
        out.push_back(row);
    std::sort(out.begin(), out.end(), [](const QVariant& a, const QVariant& b) {
        return a.toMap().value(S("createdMs")).toDouble() < b.toMap().value(S("createdMs")).toDouble();
    });
    return out;
}

void CoreBackend::storeTransfer(const v1::Transfer& t, bool removed) {
    if (t.id_hex().size() != 32)
        return;
    if (removed)
        m_transfers.erase(t.id_hex());
    else
        m_transfers[t.id_hex()] = rowOf(t);
    emit transfersChanged();
}

void CoreBackend::loadTransfers() {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_list_transfers()->set_include_finished(true);
    request(msg, [this](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK)
            return;
        m_transfers.clear();
        for (const auto& t : r.list_transfers().transfers())
            m_transfers[t.id_hex()] = rowOf(t);
        emit transfersChanged();
    });
}

void CoreBackend::onTransferEvent(const v1::StateEvent& ev) {
    if (ev.has_transfer_changed()) {
        storeTransfer(ev.transfer_changed().transfer(), ev.transfer_changed().removed());
    } else if (ev.has_transfer_confirmation()) {
        storeTransfer(ev.transfer_confirmation().transfer(), false);
        emit transferConfirmationRequested(rowOf(ev.transfer_confirmation().transfer()));
    }
}

void CoreBackend::startTransfer(const QVariantMap& req, const QString& tag) {
    if (!m_ready) {
        emit transferAnswer(tag, {}, S("remotewm-core is not connected"));
        return;
    }
    v1::ClientToCore msg;
    auto* st = msg.mutable_start_transfer();
    for (const QString& p : req.value(S("paths")).toStringList())
        st->add_local_paths(p.toStdString());
    st->set_target_session_id(uuidBytes(req.value(S("sessionId")).toString()));
    st->set_target_window_id(req.value(S("windowId")).toULongLong());
    st->set_x(req.value(S("x")).toInt());
    st->set_y(req.value(S("y")).toInt());
    st->set_speculative(req.value(S("speculative")).toBool());
    st->set_drop(req.value(S("drop")).toBool());
    st->set_transfer_id(transferBytes(req.value(S("transferId")).toString()));
    st->set_source_transfer_id(transferBytes(req.value(S("sourceTransferId")).toString()));
    st->set_auto_paste(req.value(S("autoPaste")).toString().toStdString());
    request(msg, [this, tag](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) {
            emit transferAnswer(tag, {}, Q(r.error().message()));
            return;
        }
        storeTransfer(r.transfer().transfer(), false);
        emit transferAnswer(tag, rowOf(r.transfer().transfer()), {});
    });
}

void CoreBackend::cancelTransfer(const QString& id) {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_cancel_transfer()->set_transfer_id(transferBytes(id));
    request(msg, [this](const v1::Response& r) {
        if (r.has_transfer())
            storeTransfer(r.transfer().transfer(), false);
    });
}

void CoreBackend::confirmTransfer(const QString& id, bool allow) {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_confirm_transfer()->set_transfer_id(transferBytes(id));
    msg.mutable_confirm_transfer()->set_allow(allow);
    request(msg, [this](const v1::Response& r) {
        if (r.has_transfer())
            storeTransfer(r.transfer().transfer(), false);
        else if (r.error().code() != v1::ERROR_CODE_OK)
            emit notification(S("warn"), S("Transfer"), Q(r.error().message()));
    });
}

void CoreBackend::dragOut(const QString& sessionId, quint64 windowId, int x, int y, int buttons, const QString& tag) {
    if (!m_ready) {
        emit transferAnswer(tag, {}, S("remotewm-core is not connected"));
        return;
    }
    v1::ClientToCore msg;
    auto* d = msg.mutable_drag_out();
    d->set_session_id(uuidBytes(sessionId));
    d->set_window_id(windowId);
    d->set_x(x);
    d->set_y(y);
    d->set_buttons(static_cast<std::uint32_t>(buttons));
    request(msg, [this, tag](const v1::Response& r) {
        if (r.error().code() != v1::ERROR_CODE_OK) {
            emit transferAnswer(tag, {}, Q(r.error().message()));
            return;
        }
        storeTransfer(r.transfer().transfer(), false);
        emit transferAnswer(tag, rowOf(r.transfer().transfer()), {});
    });
}

void CoreBackend::endDragOut(const QString& id, bool dropped) {
    if (!m_ready)
        return;
    v1::ClientToCore msg;
    msg.mutable_end_drag_out()->set_transfer_id(transferBytes(id));
    msg.mutable_end_drag_out()->set_dropped(dropped);
    request(msg, [this](const v1::Response& r) {
        if (r.has_transfer())
            storeTransfer(r.transfer().transfer(), false);
    });
}
