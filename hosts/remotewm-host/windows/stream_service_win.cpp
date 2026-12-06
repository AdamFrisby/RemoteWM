// companion::IStreamService for remotewm-host on Windows: every start_stream runs an in-process sender (DXGI capture,
// lossless tiles, bespoke AEAD UDP keyed with the exporter secret) on its own threads until its client is gone.
#include <winsock2.h>
#include <windows.h>
#include <timeapi.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <list>
#include <mutex>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/stream/udp_transport.h"
#include "remotewm/stream/wire.h"
#include "stream_win.h"

namespace remotewm::host::win {
namespace {

constexpr const char* kLog = "host.stream";

class WinStreamService final : public companion::IStreamService, public std::enable_shared_from_this<WinStreamService> {
public:
    WinStreamService(companion::StreamConfig cfg, std::function<bool(const std::string&)> authorised)
        : cfg_(std::move(cfg)), authorised_(std::move(authorised)) {
        monitor_ = std::thread([this] { monitorLoop(); });
    }
    ~WinStreamService() override {
        stopAll();
        {
            std::lock_guard lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        if (monitor_.joinable()) monitor_.join();
    }

    bool available(std::string* why) const override {
        if (!cfg_.enabled) {
            if (why) *why = "the RemoteWM stream is disabled on this endpoint (config: stream.enabled)";
            return false;
        }
        return true;
    }

    Result<companion::StreamSessionInfo> start(companion::StreamSessionArgs& a) override {
        struct Wipe {
            companion::tls::Bytes32& s;
            ~Wipe() { ::SecureZeroMemory(s.data(), s.size()); }
        } wipe{a.secret};
        {
            std::unique_lock lk(m_);
            reapLocked();
            // A fixed port serves one session at a time: a new request (the controller reconnecting) replaces it.
            if (cfg_.udpPort != 0 && !sessions_.empty()) {
                for (auto& s : sessions_) s.stop = true;
                lk.unlock();
                joinStopped();
                lk.lock();
            }
            if (static_cast<int>(sessions_.size()) >= cfg_.maxSessions)
                return fail(ErrorCode::ResourceExhausted, "too many stream sessions on this endpoint");
        }
        auto cap = openDesktopCapture();
        if (!cap) return fail(ErrorCode::Unavailable, "desktop capture unavailable: " + cap.error().message);
        auto t = stream::UdpTransport::listen("0.0.0.0", cfg_.udpPort, a.secret);
        if (!t) return fail(ErrorCode::Unavailable, "cannot listen for the stream: " + t.error().message);
        // Windows builds have the lossless tile codecs only (no FFmpeg): a video codec request gets tiles-zstd.
        auto codec = stream::parseCodecName(a.codec.empty() ? cfg_.codec : a.codec);
        if (!codec || !stream::isTileCodec(*codec)) codec = stream::Codec::TilesZstd;
        companion::StreamSessionInfo info;
        info.udpPort = (*t)->localPort();
        info.width = cap->source->width();
        info.height = cap->source->height();
        info.codec = stream::codecName(*codec);
        info.capture = cap->kind;

        std::lock_guard lk(m_);
        auto& s = sessions_.emplace_back();
        s.owner = a.owner;
        s.transport = std::move(*t);
        s.capture = std::move(cap->source);
        s.opts.enc.codec = *codec;
        s.opts.maxFps = a.maxFps ? std::min(a.maxFps, cfg_.maxFps) : cfg_.maxFps;
        s.opts.enc.fps = std::min<std::uint32_t>(s.opts.maxFps, 60);
        s.opts.sessionMode = true;
        s.opts.log = [](const std::string& line) { log::info(kLog, "sender", {{"detail", line}}); };
        Session* sp = &s;
        const int ox = cap->originX, oy = cap->originY;
        s.thread = std::thread([sp, ox, oy] {
            ::timeBeginPeriod(1);  // 1 ms waits in the capture / network loops
            DesktopInjector injector(ox, oy);
            std::uint64_t events = 0;
            const auto exit = stream::runSender(*sp->transport, *sp->capture,
                                                [&injector, &events](const stream::InputEvent& e) {
                                                    ++events;
                                                    injector.inject(e);
                                                },
                                                sp->opts, sp->stop);
            injector.finish();
            ::timeEndPeriod(1);
            log::info(kLog, "stream.ended", {{"reason", stream::toString(exit)}, {"events", events}, {"input", injector.stats()}});
            sp->done = true;
        });
        log::info(kLog, "stream.started", {{"port", info.udpPort}, {"codec", info.codec}, {"capture", info.capture},
                                           {"width", info.width}, {"height", info.height}});
        return info;
    }

    void revokeOwner(const std::string& owner) override {
        std::lock_guard lk(m_);
        for (auto& s : sessions_)
            if (s.owner == owner) s.stop = true;
    }
    void stopAll() override {
        {
            std::lock_guard lk(m_);
            for (auto& s : sessions_) s.stop = true;
        }
        joinStopped();
    }
    int activeSessions() const override {
        std::lock_guard lk(m_);
        int n = 0;
        for (const auto& s : sessions_) n += s.done ? 0 : 1;
        return n;
    }

private:
    struct Session {
        std::string owner;
        std::unique_ptr<stream::UdpTransport> transport;
        std::unique_ptr<stream::CaptureSource> capture;
        stream::SenderOptions opts;
        std::atomic<bool> stop{false}, done{false};
        std::thread thread;
    };
    // Joins every session that finished or was asked to stop (outside the lock: runSender takes up to ~10 ms).
    void joinStopped() {
        std::list<Session> finished;
        {
            std::lock_guard lk(m_);
            for (auto it = sessions_.begin(); it != sessions_.end();) {
                if (it->done || it->stop) finished.splice(finished.end(), sessions_, it++);
                else ++it;
            }
        }
        for (auto& s : finished)
            if (s.thread.joinable()) s.thread.join();
    }
    void reapLocked() {
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (it->done) {
                if (it->thread.joinable()) it->thread.join();
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
    }
    void monitorLoop() {
        std::unique_lock lk(m_);
        std::uint64_t tick = 0;
        while (!quit_) {
            cv_.wait_for(lk, std::chrono::milliseconds(500));
            reapLocked();
            if (++tick % 4 == 0 && authorised_)
                for (auto& s : sessions_)
                    if (!s.stop && !authorised_(s.owner)) {
                        s.stop = true;
                        log::info(kLog, "stream.revoked");
                    }
        }
    }

    companion::StreamConfig cfg_;
    std::function<bool(const std::string&)> authorised_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::list<Session> sessions_;  // stable addresses: the threads hold Session*
    bool quit_ = false;
    std::thread monitor_;
};

}  // namespace

std::shared_ptr<companion::IStreamService> makeWinStreamService(companion::StreamConfig cfg,
                                                                std::function<bool(const std::string&)> authorised) {
    return std::make_shared<WinStreamService>(std::move(cfg), std::move(authorised));
}

}  // namespace remotewm::host::win
