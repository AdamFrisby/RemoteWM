// In-process stand-in for remotewm-seamless-agent (protocol v2) on a unix socket, for core tests that
// need per-window streams without a real desktop: two windows (5 and 6), one keyframe each after
// the controller hello, every request recorded, Refresh answered with a fresh keyframe.
// Include before any Qt header (the seamless headers use names Qt defines as macros).
#pragma once
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "remotewm/seamless/frame_codec.h"
#include "remotewm/seamless/protocol.h"

namespace remotewm_core_test {

class FakeSeamlessAgent {
public:
    static constexpr std::uint32_t kWidth = 32, kHeight = 16;

    explicit FakeSeamlessAgent(std::string path) : path_(std::move(path)) {
        ::unlink(path_.c_str());
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, path_.c_str(), std::min(path_.size(), sizeof(sa.sun_path) - 1));
        listener_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        ok_ = listener_ >= 0 && ::bind(listener_, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0 &&
              ::listen(listener_, 4) == 0;
        thread_ = std::thread([this] { run(); });
    }
    ~FakeSeamlessAgent() {
        stop_ = true;
        ::shutdown(listener_, SHUT_RDWR);
        {
            std::lock_guard lock(mutex_);
            if (conn_ >= 0)
                ::shutdown(conn_, SHUT_RDWR);
        }
        thread_.join();
        ::close(listener_);
        ::unlink(path_.c_str());
    }
    bool ok() const { return ok_; }
    const std::string& path() const { return path_; }
    // The byte every pixel of window `id` holds in the keyframe number `n` (1-based) sent for it.
    static std::uint8_t fill(remotewm::seamless::RemoteWindowId id, int n) {
        return static_cast<std::uint8_t>(id * 16 + n);
    }

    std::vector<remotewm::seamless::Request> requests() const {
        std::lock_guard lock(mutex_);
        return requests_;
    }
    int count(remotewm::seamless::Request::Kind kind, remotewm::seamless::RemoteWindowId window) const {
        std::lock_guard lock(mutex_);
        int n = 0;
        for (const auto& r : requests_)
            n += r.kind == kind && r.window == window ? 1 : 0;
        return n;
    }
    // The tier most recently requested for `window`, or nullopt.
    std::optional<remotewm::seamless::StreamTier> lastTier(remotewm::seamless::RemoteWindowId window) const {
        std::lock_guard lock(mutex_);
        std::optional<remotewm::seamless::StreamTier> out;
        for (const auto& r : requests_)
            if (r.kind == remotewm::seamless::Request::Kind::SetTier && r.window == window)
                out = r.tier;
        return out;
    }
    int keyframesSent(remotewm::seamless::RemoteWindowId window) const {
        std::lock_guard lock(mutex_);
        return window == 5 ? keyframes5_ : keyframes6_;
    }
    int connections() const { return connections_; }

private:
    void run() {
        while (!stop_) {
            const int c = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
            if (c < 0)
                break;
            {
                std::lock_guard lock(mutex_);
                conn_ = c;
            }
            ++connections_;
            serve(c);
            {
                std::lock_guard lock(mutex_);
                conn_ = -1;
            }
            ::close(c);
        }
    }
    static bool say(int c, const std::string& s) {
        std::size_t off = 0;
        while (off < s.size()) {
            const ssize_t n = ::send(c, s.data() + off, s.size() - off, MSG_NOSIGNAL);
            if (n <= 0)
                return false;
            off += static_cast<std::size_t>(n);
        }
        return true;
    }
    static bool readLine(int c, std::string* out) {
        out->clear();
        char ch;
        for (;;) {
            const ssize_t n = ::read(c, &ch, 1);
            if (n != 1)
                return false;
            if (ch == '\n')
                return true;
            if (out->size() < (1u << 16))
                out->push_back(ch);
        }
    }
    std::string keyframe(remotewm::seamless::RemoteWindowId id) {
        int n = 0;
        {
            std::lock_guard lock(mutex_);
            n = id == 5 ? ++keyframes5_ : ++keyframes6_;
        }
        remotewm::seamless::FrameEncoder e;
        std::vector<std::byte> px(std::size_t{kWidth} * kHeight * 4, std::byte{fill(id, n)});
        e.begin(id, 1, kWidth, kHeight, remotewm::seamless::kFrameKeyframe);
        (void)e.addRect(
            remotewm::seamless::Rect{0, 0, static_cast<std::int32_t>(kWidth), static_cast<std::int32_t>(kHeight)},
            px.data(), std::size_t{kWidth} * 4);
        return e.finish(true);
    }
    void serve(int c) {
        using namespace remotewm::seamless;
        Hello h;
        h.version = 1;
        h.agent = "fake-core-test/1";
        h.mode = SeamlessMode::RegionCarved;
        h.caps = {"window_list",       "focus", "raise", "close", "minimise", "move_resize",
                  "per_window_pixels", "input", "cursor"};
        h.desktopWidth = 800;
        h.desktopHeight = 600;
        h.maxVersion = 2;
        DesktopSnapshot snap;
        snap.desktopWidth = 800;
        snap.desktopHeight = 600;
        for (RemoteWindowId id : {RemoteWindowId{5}, RemoteWindowId{6}}) {
            RemoteWindow w;
            w.id = id;
            w.title = id == 5 ? "five" : "six";
            w.appId = "fake";
            w.rect = {static_cast<std::int32_t>(id) * 10, 20, static_cast<std::int32_t>(kWidth),
                      static_cast<std::int32_t>(kHeight)};
            w.state.mapped = true;
            w.stacking = static_cast<std::uint32_t>(id);
            snap.windows.push_back(w);
        }
        if (!say(c, encode(h) + encode(snap)))
            return;
        std::string line;
        if (!readLine(c, &line))
            return;
        auto hello = parseRequest(line);
        if (!hello || hello->kind != Request::Kind::Hello)
            return;
        HelloAck ack;
        ack.req = hello->req;
        ack.frames = hello->hello.frames;
        ack.encoding = PixelEncoding::Zlib;
        ack.input = hello->hello.input;
        ack.cursor = ack.frames;
        if (!say(c, encode(ack)))
            return;
        if (ack.frames && (!say(c, keyframe(5)) || !say(c, keyframe(6))))
            return;
        while (readLine(c, &line)) {
            auto req = parseRequest(line);
            if (!req)
                continue;
            {
                std::lock_guard lock(mutex_);
                requests_.push_back(*req);
            }
            if (req->kind == Request::Kind::Refresh && (req->window == 5 || req->window == 6) &&
                !say(c, keyframe(req->window)))
                return;
            if (req->req != 0 && req->kind != Request::Kind::SyncAck) {
                RequestResult rr;
                rr.req = req->req;
                rr.ok = true;
                if (!say(c, encode(rr)))
                    return;
            }
        }
    }

    std::string path_;
    int listener_ = -1;
    bool ok_ = false;
    std::atomic<bool> stop_{false};
    std::atomic<int> connections_{0};
    mutable std::mutex mutex_;
    int conn_ = -1;
    std::vector<remotewm::seamless::Request> requests_;
    int keyframes5_ = 0, keyframes6_ = 0;
    std::thread thread_;
};

}  // namespace remotewm_core_test
