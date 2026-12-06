#include "transfers.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

#include "remotewm/seamless/protocol.h"
#include "x11.h"

namespace remotewm::agent {

namespace {
std::string frame(const transfer::Message& m) {
    return seamless::encodeTransferMessage(transfer::encode(m));
}

std::string defaultRoot() {
    if (const char* x = std::getenv("XDG_CACHE_HOME"); x && x[0] == '/')
        return std::string(x) + "/remotewm-host/drops";
    if (const char* h = std::getenv("HOME"); h && h[0] == '/')
        return std::string(h) + "/.cache/remotewm-host/drops";
    return {};
}

const char* reasonFor(const Error& e) {
    switch (e.code) {
        case ErrorCode::ResourceExhausted:
            return transfer::reason::kLimit;
        case ErrorCode::ProtocolError:
            return transfer::reason::kProtocol;
        default:
            return transfer::reason::kIo;
    }
}
}  // namespace

TransferHub::TransferHub(std::string stagingRoot)
    : rootPath_(stagingRoot.empty() ? defaultRoot() : std::move(stagingRoot)) {
    wakeFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    const int fd = wakeFd_;
    wakeHolder_ = std::shared_ptr<int>(new int(fd), [](int* p) {
        ::close(*p);
        delete p;
    });
    if (rootPath_.empty()) {
        why_ = "no HOME / XDG_CACHE_HOME for the staging directory";
        return;
    }
    auto r = transfer::StagingRoot::open(rootPath_);
    if (!r) {
        why_ = r.error().message;
        return;
    }
    root_ = *r;
    std::string lazyWhy;
    lazy_ = LazyMount::available(&lazyWhy);
    if (std::getenv("REMOTEWM_AGENT_NO_LAZY")) {
        lazy_ = false;
        lazyWhy = "disabled (REMOTEWM_AGENT_NO_LAZY)";
    }
    std::fprintf(stderr, "remotewm-seamless-agent: transfers staged under %s; lazy drops %s%s\n", rootPath_.c_str(),
                 lazy_ ? "available (FUSE)" : "unavailable: ", lazy_ ? "" : lazyWhy.c_str());
}

TransferHub::~TransferHub() {
    for (auto& [id, in] : in_) {
        in.mount.reset();  // unmount before the staging directory could go
        if (in.receiver->state() == transfer::Receiver::State::Receiving)
            in.receiver->cancel(transfer::reason::kDisconnected);
    }
    detached_.clear();
}

void TransferHub::drainWake() {
    std::uint64_t v;
    (void)!::read(wakeFd_, &v, sizeof v);
}

void TransferHub::sendTo(int client, const transfer::Message& m) {
    if (client > 0)
        control_[client] += frame(m);
}

void TransferHub::handle(int client, const transfer::Message& m) {
    const transfer::TransferId& id = transfer::transferIdOf(m);
    if (auto* offer = std::get_if<transfer::Offer>(&m)) {
        if (auto it = in_.find(id); it != in_.end()) {  // re-offer after a reconnect
            In& in = it->second;
            in.client = client;
            in.receiver->setConnected(true);
            if (auto s = in.receiver->handle(m); !s)
                sendTo(client, in.receiver->cancelMessage());
            return;
        }
        if (!root_ || out_.contains(id)) {
            sendTo(client, transfer::Cancel{id, root_ ? transfer::reason::kProtocol : transfer::reason::kIo});
            return;
        }
        transfer::ReceiverOptions ro;
        ro.os = transfer::TargetOs::Linux;
        std::weak_ptr<int> wake = wakeHolder_;
        ro.wake = [wake] {
            if (auto fd = wake.lock()) {
                const std::uint64_t one = 1;
                (void)!::write(*fd, &one, sizeof one);
            }
        };
        auto r = transfer::Receiver::create(*offer, root_, ro);
        if (!r) {
            std::fprintf(stderr, "remotewm-seamless-agent: refused transfer %s: %s\n", id.str().c_str(),
                         r.error().message.c_str());
            sendTo(client, transfer::Cancel{id, reasonFor(r.error())});
            return;
        }
        std::fprintf(stderr, "remotewm-seamless-agent: controller #%d transfer %s in: %zu files, %llu bytes%s\n",
                     client, id.str().c_str(), offer->manifest.fileCount(),
                     static_cast<unsigned long long>(offer->manifest.totalBytes()),
                     offer->speculative ? " (speculative)" : "");
        In in;
        in.receiver = *r;
        in.client = client;
        in_.emplace(id, std::move(in));
        return;
    }
    if (std::holds_alternative<transfer::Pull>(m)) {
        auto it = out_.find(id);
        if (it == out_.end()) {
            sendTo(client, transfer::Cancel{id, transfer::reason::kUnknownTransfer});
            return;
        }
        it->second.client = client;
        it->second.sender->reset();
        (void)it->second.sender->handle(m);
        return;
    }
    if (auto it = in_.find(id); it != in_.end()) {
        In& in = it->second;
        if (in.client != client) {
            in.client = client;
            in.receiver->setConnected(true);
        }
        (void)in.receiver->handle(m);  // failures show in its state
        if (in.receiver->state() != transfer::Receiver::State::Receiving && !in.finishedReported)
            finishIncoming(id, in);
        return;
    }
    if (auto it = out_.find(id); it != out_.end()) {
        it->second.client = client;
        if (auto s = it->second.sender->handle(m); !s)
            sendTo(client, it->second.sender->cancelMessage());
        return;
    }
    if (!std::holds_alternative<transfer::Cancel>(m))
        sendTo(client, transfer::Cancel{id, transfer::reason::kUnknownTransfer});
}

void TransferHub::produce(int client, std::string& out, std::size_t budget) {
    const std::size_t start = out.size();
    if (auto it = control_.find(client); it != control_.end()) {
        out += it->second;
        control_.erase(it);
    }
    for (auto& [id, in] : in_) {
        if (in.client != client)
            continue;
        for (auto& m : in.receiver->poll())
            out += frame(m);
        if (in.receiver->state() != transfer::Receiver::State::Receiving && !in.finishedReported)
            finishIncoming(id, in);
    }
    for (bool any = true; any && out.size() - start < budget;) {
        any = false;
        for (auto& [id, o] : out_)
            if (o.client == client)
                if (auto m = o.sender->next()) {
                    out += frame(*m);
                    any = true;
                }
    }
    for (auto it = out_.begin(); it != out_.end();) {
        if (it->second.sender->finished()) {
            std::fprintf(stderr, "remotewm-seamless-agent: transfer %s out: %s\n", it->first.str().c_str(),
                         it->second.sender->state() == transfer::Sender::State::Complete
                             ? "complete"
                             : it->second.sender->error().c_str());
            it = out_.erase(it);
        } else {
            ++it;
        }
    }
}

bool TransferHub::hasOutput(int client) const {
    if (control_.contains(client))
        return true;
    for (const auto& [id, o] : out_)
        if (o.client == client && o.sender->pending())
            return true;
    return false;
}

void TransferHub::clientGone(int client) {
    control_.erase(client);
    const std::uint64_t now = nowMs();
    for (auto& [id, in] : in_)
        if (in.client == client) {
            in.client = 0;
            in.unboundSince = now;
            in.receiver->setConnected(false);  // blocked lazy reads fail now with EIO
        }
    for (auto& [id, o] : out_)
        if (o.client == client) {
            o.client = 0;
            o.unboundSince = now;
            o.sender->reset();
        }
}

void TransferHub::finishIncoming(const transfer::TransferId& id, In& in) {
    in.finishedReported = true;
    const bool ok = in.receiver->state() == transfer::Receiver::State::Complete;
    std::fprintf(stderr, "remotewm-seamless-agent: transfer %s in: %s\n", id.str().c_str(),
                 ok ? "staged" : in.receiver->error().c_str());
    if (in.mount) {
        // Hydrated: the mount goes, the same paths now name the real staged files. Files an application still
        // has open keep being served by the detached mount until closed.
        in.mount->detach();
        if (ok)
            detached_.push_back(std::move(in.mount));
        else
            in.mount.reset();
    }
    if (!ok)
        in.receiver->discard();
    if (incomingFinished_)
        incomingFinished_(id, ok);
}

std::shared_ptr<transfer::Receiver> TransferHub::incoming(const transfer::TransferId& id) const {
    auto it = in_.find(id);
    return it == in_.end() ? nullptr : it->second.receiver;
}

std::vector<std::string> TransferHub::dropPaths(const transfer::TransferId& id, std::string& error) {
    auto it = in_.find(id);
    if (it == in_.end()) {
        error = "unknown_transfer";
        return {};
    }
    In& in = it->second;
    if (in.receiver->state() == transfer::Receiver::State::Failed) {
        error = "transfer_failed";
        return {};
    }
    in.receiver->commit();  // a speculative transfer is wanted now
    if (in.receiver->state() == transfer::Receiver::State::Complete || in.mount)
        return in.receiver->topLevelPaths();
    if (!lazy_) {
        error = "not_staged";
        return {};
    }
    in.tree = std::make_shared<transfer::LazyTree>(in.receiver);
    std::string why;
    in.mount = LazyMount::mount(in.tree, in.receiver->filesPath(), why);
    if (!in.mount) {
        std::fprintf(stderr, "remotewm-seamless-agent: lazy mount for %s failed (%s): dropping when staged\n",
                     id.str().c_str(), why.c_str());
        error = "not_staged";
        return {};
    }
    std::fprintf(stderr, "remotewm-seamless-agent: transfer %s mounted lazily\n", id.str().c_str());
    return in.receiver->topLevelPaths();
}

transfer::TransferId TransferHub::addOutgoing(transfer::LocalManifest local,
                                              std::shared_ptr<transfer::FileSource> source) {
    const transfer::TransferId id = transfer::TransferId::random();
    Out o;
    o.sender = std::make_unique<transfer::Sender>(id, std::move(local.manifest), std::move(source));
    o.created = o.unboundSince = nowMs();
    out_.emplace(id, std::move(o));
    return id;
}

int TransferHub::tick(std::uint64_t now) {
    for (auto it = in_.begin(); it != in_.end();) {
        In& in = it->second;
        const auto state = in.receiver->state();
        if (state == transfer::Receiver::State::Receiving && in.client == 0 &&
            now > in.unboundSince + kOrphanTimeoutMs) {
            std::fprintf(stderr, "remotewm-seamless-agent: transfer %s expired without a controller\n",
                         it->first.str().c_str());
            in.mount.reset();
            in.receiver->cancel(transfer::reason::kExpired);
            in.finishedReported = true;
            if (incomingFinished_)
                incomingFinished_(it->first, false);
            it = in_.erase(it);
            continue;
        }
        if (state != transfer::Receiver::State::Receiving && !in.finishedReported)
            finishIncoming(it->first, in);
        if (state == transfer::Receiver::State::Failed && in.finishedReported) {
            it = in_.erase(it);
            continue;
        }
        ++it;
    }
    for (auto it = out_.begin(); it != out_.end();) {
        const bool orphan = it->second.client == 0 && now > it->second.unboundSince + kOrphanTimeoutMs;
        it = orphan || it->second.sender->finished() ? out_.erase(it) : std::next(it);
    }
    std::erase_if(detached_, [](const auto& m) { return m->finished(); });
    if (root_ && now >= nextCleanupMs_) {
        nextCleanupMs_ = now + 10 * 60 * 1000;
        std::set<transfer::TransferId> keep;
        for (const auto& [id, in] : in_)
            if (in.receiver->state() == transfer::Receiver::State::Receiving || in.mount)
                keep.insert(id);
        if (const std::size_t n = root_->cleanup(std::chrono::seconds(kStagingMaxAgeSeconds), keep))
            std::fprintf(stderr, "remotewm-seamless-agent: removed %zu expired staged transfers\n", n);
        // Forget staged transfers whose directories are gone.
        for (auto it = in_.begin(); it != in_.end();)
            it = it->second.finishedReported && !root_->exists(it->first) ? in_.erase(it) : std::next(it);
    }
    return 1000;
}

}  // namespace remotewm::agent
