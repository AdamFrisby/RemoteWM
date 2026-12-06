// remotewm-rdp-worker: clipboard files (ADR 0012 phase 2) between core and the engine. Qt thread only.
//
// Controller -> remote: core sends FileClipboardOffer (the list) and FileClipboardFds (one descriptor per file,
// opened by core at drag time). Once every descriptor is here the list goes onto the remote clipboard
// (RdpEngine::setClipboardFiles); the engine serves FileContentsRequest from these descriptors only, clamped to the
// declared sizes. With `paste` the bridge then "drops by paste": activates the RemoteApp window (if any), clicks
// at the drop point and sends Ctrl+V. Remote -> controller: the server's file list is reported as RemoteFileList and
// ranges are read on core's request (RemoteFileRead -> FileContentsRequest RANGE).
#pragma once
#include <unistd.h>

#include <QTimer>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/log.h"
#include "remotewm/ipc/auth.h"
#include "remotewm/ipc/connection.h"
#include "remotewm/rdp/engine.h"
#include "worker_control.pb.h"

namespace remotewm::rdp_worker {

namespace pb = remotewm::v1;

// Descriptors opened by core, by list index. pread only; the engine thread reads, the Qt thread owns.
class FdClipSource final : public rdp::ClipFileSource {
public:
    ~FdClipSource() override {
        for (auto& [i, fd] : fds_)
            ::close(fd);
    }
    void adopt(std::uint32_t index, int fd) {
        std::lock_guard lk(mu_);
        if (auto it = fds_.find(index); it != fds_.end())
            ::close(it->second);
        fds_[index] = fd;
    }
    std::size_t count() const {
        std::lock_guard lk(mu_);
        return fds_.size();
    }
    Status read(std::uint32_t index, std::uint64_t offset, std::span<std::uint8_t> out) override {
        int fd = -1;
        {
            std::lock_guard lk(mu_);
            if (auto it = fds_.find(index); it != fds_.end())
                fd = it->second;
        }
        if (fd < 0)
            return fail(ErrorCode::NotFound, "no descriptor");
        std::size_t done = 0;
        while (done < out.size()) {
            const ssize_t n = ::pread(fd, out.data() + done, out.size() - done, static_cast<off_t>(offset + done));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return fail(ErrorCode::IoError, "source_changed");  // shorter than declared, or an error
            done += static_cast<std::size_t>(n);
        }
        return {};
    }

private:
    mutable std::mutex mu_;
    std::map<std::uint32_t, int> fds_;
};

class FileClipBridge {
public:
    struct Hooks {
        std::function<void(pb::WorkerToCore&)> send;
        std::function<rdp::RdpEngine*()> engine;
        std::function<bool()> toRemoteAllowed, fromRemoteAllowed;
    };
    explicit FileClipBridge(Hooks hooks) : h_(std::move(hooks)) {}

    // ---- core -> worker
    void onOffer(const pb::FileClipboardOffer& o) {
        if (offer_)
            cancelCurrent(pb::FILE_CLIPBOARD_STATE_REPLACED);
        if (!h_.toRemoteAllowed())
            return status(o.transfer_id(), pb::FILE_CLIPBOARD_STATE_FAILED, "refused_clipboard");
        if (o.entries_size() == 0 || o.entries_size() > static_cast<int>(rdp::kMaxClipFiles) ||
            o.transfer_id().size() != 16)
            return status(o.transfer_id(), pb::FILE_CLIPBOARD_STATE_FAILED, "limit_exceeded");
        Offer off;
        off.transfer = o.transfer_id();
        off.engineId = ++nextOfferId_;
        off.paste = o.paste();
        off.window = o.window_id();
        off.x = o.x();
        off.y = o.y();
        off.fdCount = o.fd_count();
        off.source = std::make_shared<FdClipSource>();
        for (const auto& e : o.entries())
            off.entries.push_back({e.path(), e.directory(), e.directory() ? 0 : e.size(), e.mtime_ns()});
        offer_ = std::move(off);
        log::info(
            "rdp.worker", "worker.file_offer",
            {{"files", static_cast<std::uint64_t>(o.fd_count())}, {"entries", o.entries_size()}, {"paste", o.paste()}});
        maybeAnnounce();
    }
    void onFds(const pb::FileClipboardFds& f, ipc::ReceivedFds& fds) {
        if (!offer_ || f.transfer_id() != offer_->transfer)
            return;  // descriptors close with `fds`
        for (int i = 0; i < f.entry_index_size() && static_cast<std::size_t>(i) < fds.size(); ++i) {
            const std::uint32_t idx = f.entry_index(i);
            if (idx >= offer_->entries.size() || offer_->entries[idx].directory)
                continue;
            const int fd = fds.take(static_cast<std::size_t>(i));
            if (fd >= 0)
                offer_->source->adopt(idx, fd);
        }
        maybeAnnounce();
    }
    void onCancel(const pb::FileClipboardCancel& c) {
        if (offer_ && offer_->transfer == c.transfer_id()) {
            if (auto* e = h_.engine(); e && offer_->announced)
                (void)e->clearClipboardFiles(offer_->engineId);
            offer_.reset();
        }
    }
    void onRemoteRead(const pb::RemoteFileRead& r) {
        auto it = lists_.find(r.list_id());
        auto* e = h_.engine();
        if (it == lists_.end() || !e || !h_.fromRemoteAllowed())
            return answerError(r.list_id(), r.request_id(), pb::ERROR_CODE_NOT_FOUND, "unknown list");
        auto id = e->requestRemoteFile(it->second, r.index(), r.offset(), r.length());
        if (!id)
            return answerError(r.list_id(), r.request_id(), pb::ERROR_CODE_UNAVAILABLE, id.error().message);
        reads_[*id] = {r.list_id(), r.request_id()};
    }
    void onRemoteCancel(const pb::RemoteFileCancel& c) {
        for (auto it = reads_.begin(); it != reads_.end();)
            it = it->second.first == c.list_id() ? reads_.erase(it) : std::next(it);
    }

    // ---- engine -> worker (already on the Qt thread)
    void onFilesEvent(std::uint64_t offerId, rdp::ClipFilesEvent ev, std::uint64_t bytes, std::uint64_t reads,
                      std::uint32_t touched) {
        if (!offer_ || offer_->engineId != offerId)
            return;
        const std::string tid = offer_->transfer;
        switch (ev) {
            case rdp::ClipFilesEvent::Announced:
                status(tid, pb::FILE_CLIPBOARD_STATE_ANNOUNCED);
                if (offer_->paste && !offer_->pasted)
                    pasteAt(*offer_);
                break;
            case rdp::ClipFilesEvent::AnnounceFailed:
                status(tid, pb::FILE_CLIPBOARD_STATE_FAILED, "announce_refused");
                offer_.reset();
                break;
            case rdp::ClipFilesEvent::ListRequested:
            case rdp::ClipFilesEvent::Progress:
                status(tid, pb::FILE_CLIPBOARD_STATE_SERVING, {}, bytes, reads, touched);
                break;
            case rdp::ClipFilesEvent::Replaced:
                status(tid, pb::FILE_CLIPBOARD_STATE_REPLACED, {}, bytes, reads, touched);
                offer_.reset();
                break;
        }
    }
    void onRemoteFiles(std::uint64_t serial, std::vector<rdp::ClipFileEntry> entries, const std::string& error) {
        // Old lists are forgotten (the engine refuses reads of them anyway).
        lists_.clear();
        if (!h_.fromRemoteAllowed())
            return;
        pb::WorkerToCore m;
        auto* l = m.mutable_remote_file_list();
        auto id = ipc::generateToken(16);
        if (!id)
            return;
        l->set_list_id(*id);
        l->set_cleared(entries.empty() && error.empty());
        l->set_error(error.substr(0, 200));
        std::uint32_t i = 0;
        for (const auto& e : entries) {
            auto* fe = l->add_entries();
            fe->set_index(i++);
            fe->set_path(e.path);
            fe->set_directory(e.directory);
            fe->set_size(e.size);
            fe->set_mtime_ns(e.mtimeNs);
        }
        if (!entries.empty())
            lists_[*id] = serial;
        h_.send(m);
    }
    void onRemoteData(std::uint64_t engineReq, Result<std::vector<std::uint8_t>> r) {
        auto it = reads_.find(engineReq);
        if (it == reads_.end())
            return;
        const auto [listId, coreReq] = it->second;
        reads_.erase(it);
        if (!r)
            return answerError(listId, coreReq, pb::ERROR_CODE_UNAVAILABLE, r.error().message);
        pb::WorkerToCore m;
        auto* d = m.mutable_remote_file_data();
        d->set_list_id(listId);
        d->set_request_id(coreReq);
        d->set_data(r->data(), r->size());
        h_.send(m);
    }
    // The engine went away (disconnect / reconnect): nothing survives it.
    void reset() {
        if (offer_)
            status(offer_->transfer, pb::FILE_CLIPBOARD_STATE_FAILED, "disconnected");
        offer_.reset();
        for (const auto& [eng, req] : reads_)
            answerError(req.first, req.second, pb::ERROR_CODE_UNAVAILABLE, "disconnected");
        reads_.clear();
        lists_.clear();
    }

private:
    struct Offer {
        std::string transfer;
        std::uint64_t engineId = 0;
        std::vector<rdp::ClipFileEntry> entries;
        std::shared_ptr<FdClipSource> source;
        std::uint32_t fdCount = 0;
        bool paste = false, announced = false, pasted = false;
        std::uint64_t window = 0;
        std::int32_t x = 0, y = 0;
    };

    void maybeAnnounce() {
        if (!offer_ || offer_->announced || offer_->source->count() < offer_->fdCount)
            return;
        auto* e = h_.engine();
        if (!e)
            return status(offer_->transfer, pb::FILE_CLIPBOARD_STATE_FAILED, "disconnected");
        offer_->announced = true;
        if (auto st = e->setClipboardFiles(offer_->engineId, offer_->entries, offer_->source); !st) {
            const std::string why =
                st.error().code == ErrorCode::Unsupported ? "unsupported_rdp_files" : "announce_failed";
            status(offer_->transfer, pb::FILE_CLIPBOARD_STATE_FAILED, why);
            offer_.reset();
        }
    }
    // Drop by paste: (RemoteApp) activate the window, click at the drop point, Ctrl+V. Spaced out so that the
    // window has focus before the keys arrive.
    void pasteAt(Offer& o) {
        o.pasted = true;
        auto* e = h_.engine();
        if (!e)
            return;
        const auto x = static_cast<std::uint16_t>(std::clamp(o.x, 0, 65535));
        const auto y = static_cast<std::uint16_t>(std::clamp(o.y, 0, 65535));
        if (o.window)
            (void)e->railActivate(static_cast<std::uint32_t>(o.window));
        const std::string tid = o.transfer;
        const std::uint64_t id = o.engineId;
        auto still = [this, id] { return offer_ && offer_->engineId == id ? h_.engine() : nullptr; };
        QTimer::singleShot(o.window ? 150 : 0, [still, x, y] {
            if (auto* en = still()) {
                (void)en->sendMouseMove(x, y);
                (void)en->sendMouseButton(rdp::MouseButton::Left, true, x, y);
                (void)en->sendMouseButton(rdp::MouseButton::Left, false, x, y);
            }
        });
        QTimer::singleShot(o.window ? 500 : 350, [this, still, tid] {
            auto* en = still();
            if (!en)
                return;
            constexpr std::uint8_t kCtrl = 0x1D, kV = 0x2F;
            (void)en->sendKey(kCtrl, false, true);
            (void)en->sendKey(kV, false, true);
            (void)en->sendKey(kV, false, false);
            (void)en->sendKey(kCtrl, false, false);
            status(tid, pb::FILE_CLIPBOARD_STATE_PASTED);
        });
    }
    void cancelCurrent(pb::FileClipboardState st) {
        if (!offer_)
            return;
        status(offer_->transfer, st);
        offer_.reset();
    }
    void status(const std::string& tid, pb::FileClipboardState st, const std::string& error = {},
                std::uint64_t bytes = 0, std::uint64_t reads = 0, std::uint32_t touched = 0) {
        pb::WorkerToCore m;
        auto* s = m.mutable_file_clipboard_status();
        s->set_transfer_id(tid);
        s->set_state(st);
        s->set_error(error);
        s->set_bytes_served(bytes);
        s->set_reads(reads);
        s->set_files_touched(touched);
        h_.send(m);
    }
    void answerError(const std::string& listId, std::uint64_t req, pb::ErrorCode code, const std::string& why) {
        pb::WorkerToCore m;
        auto* d = m.mutable_remote_file_data();
        d->set_list_id(listId);
        d->set_request_id(req);
        d->mutable_error()->set_code(code);
        d->mutable_error()->set_message(why.substr(0, 200));
        h_.send(m);
    }

    Hooks h_;
    std::optional<Offer> offer_;
    std::uint64_t nextOfferId_ = 0;
    std::map<std::string, std::uint64_t> lists_;                            // list id -> engine list serial
    std::map<std::uint64_t, std::pair<std::string, std::uint64_t>> reads_;  // engine request -> (list id, core request)
};

}  // namespace remotewm::rdp_worker
