#include "file_channel.h"

namespace remotewm::host {
using namespace std::chrono_literals;
using namespace transfer;

FileChannel::~FileChannel() {
    for (auto& [id, slot] : incoming_)
        if (slot.receiver)
            slot.receiver->cancel(reason::kDisconnected);
}

void FileChannel::send(const Message& msg) {
    reply_ += seamless::encodeTransferMessage(transfer::encode(msg));
}

bool FileChannel::receive(const std::string& payload) {
    if (reply_.size() > (1u << 20))
        return false;
    auto msg = transfer::decode(std::span(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
    if (!msg)
        return false;
    const auto id = transferIdOf(*msg);
    if (sender_ && sourceId_ == id) {
        sourceActivity_ = Clock::now();
        if (!sender_->handle(*msg))
            send(sender_->cancelMessage());
        return true;
    }
    if (incoming_.size() >= 8 && !incoming_.contains(id)) {
        send(Cancel{id, reason::kBusy});
        return true;
    }
    if (auto* offer = std::get_if<Offer>(&*msg)) {
        auto& slot = incoming_[id];
        if (slot.receiver)
            return false;
        ReceiverOptions options;
        options.os = hostOs();
        auto result = Receiver::create(*offer, root_, options);
        if (!result) {
            send(Cancel{id, reason::kIo});
            if (slot.drop)
                reply_ += seamless::encode(seamless::RequestResult{slot.drop->req, false, "staging_failed"});
            incoming_.erase(id);
        } else {
            slot.activity = Clock::now();
            slot.receiver = *result;
            if (slot.drop)
                slot.receiver->commit();
        }
    } else if (auto it = incoming_.find(id); it != incoming_.end() && it->second.receiver) {
        auto& slot = it->second;
        slot.activity = Clock::now();
        slot.receiver->handle(*msg);  // poll() emits cancellation on failure
    } else if (!std::holds_alternative<Cancel>(*msg)) {
        send(Cancel{id, reason::kUnknownTransfer});
    }
    return true;
}

std::string FileChannel::request(const seamless::Request& req, HostBackend& backend,
                                 const seamless::RemoteWindow* window) {
    using Kind = seamless::Request::Kind;
    if (req.kind == Kind::DragOutEnd) {
        if (sender_ && req.transfer == sourceId_.str() && !req.dropped)
            sender_.reset();
        return {};
    }
    if (!window || window->state.overrideRedirect)
        return "not_found";
    if (req.kind == Kind::Drop) {
        auto id = TransferId::parse(req.transfer);
        if (!id || (sender_ && *id == sourceId_))
            return "invalid_transfer";
        if (!incoming_.contains(*id) && incoming_.size() >= 8)
            return "busy";
        // A control message can overtake the bulk offer.
        auto& slot = incoming_[*id];
        if (slot.drop)
            return "already_dropped";
        slot.drop = req;
        if (slot.receiver)
            slot.receiver->commit();
        return "-";  // acknowledge after the target receives complete files
    }
    if (req.kind != Kind::DragOut || sender_ || !(req.buttons & 1u))
        return "no_drag";
    const auto paths = backend.catchFileDrag(*window);
    if (paths.empty())
        return "no_files";
    auto local = buildManifest(paths);
    if (!local || local->manifest.entries.empty() || !local->skipped.empty())
        return "unavailable_files";
    auto files = FdFileSource::openAll(*local);
    if (!files)
        return "unavailable_files";
    sourceId_ = TransferId::random();
    sourceActivity_ = Clock::now();
    reply_ += seamless::encode(seamless::DragSource{req.req, sourceId_.str(), local->manifest.fileCount(),
                                                   local->manifest.totalBytes()});
    reply_ += seamless::encode(seamless::RequestResult{req.req, true, {}});
    sender_.emplace(sourceId_, std::move(local->manifest), *files);
    return "-";
}

std::string FileChannel::produce(HostBackend& backend,
                                const std::map<seamless::RemoteWindowId, seamless::RemoteWindow>& windows) {
    const auto now = Clock::now();
    for (auto it = incoming_.begin(); it != incoming_.end();) {
        auto& slot = it->second;
        const auto& receiver = slot.receiver;
        const bool receiving = receiver && receiver->state() == Receiver::State::Receiving;
        const bool expired = now - slot.activity > (receiving ? 5min : 15s);
        if (expired && receiver && receiver->state() == Receiver::State::Receiving)
            send(receiver->cancel(reason::kExpired));
        if (receiver)
            for (const auto& msg : receiver->poll())
                send(msg);
        // A tiny file can finish before its control message arrives.
        if (!expired && (!receiver || receiving ||
                         (!slot.drop && receiver->state() == Receiver::State::Complete))) {
            ++it;
            continue;
        }
        if (slot.drop) {
            const auto& drop = *slot.drop;
            std::string error = "transfer_failed";
            if (receiver && receiver->state() == Receiver::State::Complete) {
                const auto w = windows.find(drop.window);
                error = w == windows.end() || w->second.state.overrideRedirect
                            ? "not_found"
                            : backend.dropFiles(w->second, drop.point, receiver->topLevelPaths());
            }
            reply_ += seamless::encode(seamless::RequestResult{drop.req, error.empty(), error});
        }
        if (receiver && (!slot.drop || receiver->state() != Receiver::State::Complete))
            receiver->discard();
        it = incoming_.erase(it);
    }
    if (sender_) {
        if (now - sourceActivity_ > 5min) {
            send(Cancel{sourceId_, reason::kExpired});
            sender_.reset();
        } else {
            while (reply_.size() < (256u << 10)) {
                auto msg = sender_->next();
                if (!msg)
                    break;
                send(*msg);
            }
            if (sender_->finished())
                sender_.reset();
        }
    }
    return std::exchange(reply_, {});
}
}  // namespace remotewm::host
