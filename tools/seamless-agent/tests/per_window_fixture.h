// Shared by the per-window integration tests: a recording frame sink and a fixture that drives
// remotewm-seamless-agent (Xvfb + openbox) through the controller-side AgentClient.
#pragma once
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

#include "agent_fixture.h"

namespace remotewm::seamless::testing_support {

struct RecordingSink : IWindowFrameSink {
    struct Surface {
        std::uint32_t w = 0, h = 0, generation = 0;
        bool premultiplied = false, closed = false;
        std::vector<std::byte> px;
        std::uint64_t frames = 0, resizes = 0;
        std::uint64_t damagedPixels = 0;
        std::uint64_t framePixels = 0;  // damaged pixels of the frame being received
        std::uint64_t fullFrames = 0;   // completed frames that repainted the whole window
        std::chrono::steady_clock::time_point lastFullFrame{};
    };
    mutable std::mutex m;
    std::map<RemoteWindowId, Surface> surfaces;
    int cursors = 0;
    std::atomic<int> delayMs{0};  // simulated slow consumer

    WindowBuffer resize(RemoteWindowId id, std::uint32_t w, std::uint32_t h, std::uint32_t generation,
                        const WindowFrameFormat& f) override {
        std::lock_guard lock(m);
        Surface& s = surfaces[id];
        // A new vector per generation: writes to the old buffer after resize() would be caught by ASan.
        s.px = std::vector<std::byte>(static_cast<std::size_t>(w) * h * 4, std::byte{0});
        s.w = w;
        s.h = h;
        s.generation = generation;
        s.premultiplied = f.premultipliedAlpha;
        s.closed = false;
        ++s.resizes;
        s.framePixels = 0;
        return WindowBuffer{s.px.data(), static_cast<std::size_t>(w) * 4, s.px.size()};
    }
    void damage(RemoteWindowId id, const Rect& r) override {
        std::lock_guard lock(m);
        surfaces[id].damagedPixels += static_cast<std::uint64_t>(r.w) * static_cast<std::uint64_t>(r.h);
        surfaces[id].framePixels += static_cast<std::uint64_t>(r.w) * static_cast<std::uint64_t>(r.h);
    }
    void frameComplete(RemoteWindowId id) override {
        {
            std::lock_guard lock(m);
            Surface& s = surfaces[id];
            ++s.frames;
            if (s.framePixels >= static_cast<std::uint64_t>(s.w) * s.h) {
                ++s.fullFrames;
                s.lastFullFrame = std::chrono::steady_clock::now();
            }
            s.framePixels = 0;
        }
        if (const int d = delayMs.load(); d > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(d));
    }
    void windowClosed(RemoteWindowId id) override {
        std::lock_guard lock(m);
        surfaces[id].closed = true;
    }
    void cursorChanged(const CursorImage& c) override {
        std::lock_guard lock(m);
        cursors += c.width > 0 ? 1 : 0;
    }

    Surface get(RemoteWindowId id) const {
        std::lock_guard lock(m);
        auto it = surfaces.find(id);
        return it == surfaces.end() ? Surface{} : it->second;
    }
    // Simulates a controller that dropped its copy of the window (new ring, new subscriber).
    void wipe(RemoteWindowId id) {
        std::lock_guard lock(m);
        auto it = surfaces.find(id);
        if (it != surfaces.end())
            std::fill(it->second.px.begin(), it->second.px.end(), std::byte{0});
    }
    std::uint64_t frames(RemoteWindowId id) const {
        std::lock_guard lock(m);
        auto it = surfaces.find(id);
        return it == surfaces.end() ? 0 : it->second.frames;
    }
};

struct Share {
    double green = 0, red = 0, opaque = 0;
};
// Fractions of clearly green / clearly red pixels in [x0,x1) of the surface (B,G,R,A byte order).
inline Share share(const RecordingSink::Surface& s, std::uint32_t x0 = 0, std::uint32_t x1 = UINT32_MAX) {
    x1 = std::min(x1, s.w);
    std::size_t g = 0, r = 0, a = 0, n = 0;
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) {
            const std::byte* p = s.px.data() + (static_cast<std::size_t>(y) * s.w + x) * 4;
            const int B = static_cast<int>(p[0]), G = static_cast<int>(p[1]), R = static_cast<int>(p[2]),
                      A = static_cast<int>(p[3]);
            g += (G > 200 && R < 60 && B < 60);
            r += (R > 200 && G < 60 && B < 60);
            a += A == 255;
            ++n;
        }
    if (n == 0)
        return {};
    return {static_cast<double>(g) / static_cast<double>(n), static_cast<double>(r) / static_cast<double>(n),
            static_cast<double>(a) / static_cast<double>(n)};
}

class PerWindowFixture : public AgentFixture {
protected:
    void TearDown() override {
        client_.reset();
        if (!sock_.empty())
            unlink(sock_.c_str());
        for (const auto& f : files_)
            unlink(f.c_str());
        AgentFixture::TearDown();
    }

    // Foreground defaults to the background colour so that text and the text cursor do not disturb colour checks.
    pid_t xtermRun(const std::string& title, const std::string& geometry, const std::string& bg,
                   const std::string& script, const std::string& fg = {}) {
        const pid_t p = spawn({"xterm", "-T", title, "-geometry", geometry, "-bg", bg, "-fg", fg.empty() ? bg : fg,
                               "+sb", "-e", "sh", "-c", script},
                              display_);
        clients_.push_back(p);
        return p;
    }

    void startSocketAgent() {
        sock_ = ::testing::TempDir() + "/remotewm_pw_" + std::to_string(getpid()) + ".sock";
        agent_ = spawn({REMOTEWM_AGENT_PATH, "--listen-unix", sock_}, display_);
    }
    // A further controller on the same agent (the agent serves several at once).
    std::unique_ptr<AgentClient> controller(IWindowFrameSink* sink, bool rawPixels = false, bool reconnect = true) {
        AgentClientOptions o;
        o.backoffInitialMs = 50;
        o.backoffMaxMs = 200;
        o.preferRawPixels = rawPixels;
        o.reconnect = reconnect;
        auto c = std::make_unique<AgentClient>(AgentEndpoint::unixSocket(sock_), remotewm::SessionId::generate(),
                                               remotewm::EndpointId::generate(), o);
        if (sink)
            c->setFrameSink(sink);
        EXPECT_TRUE(c->start());
        return c;
    }
    void connect(bool rawPixels = false) {
        startSocketAgent();
        client_ = controller(&sink_, rawPixels);
    }

    std::optional<TrackedWindow> find(const std::string& title) const {
        for (const auto& t : client_->windows())
            if (t.window.title == title)
                return t;
        return std::nullopt;
    }

    bool until(const std::function<bool()>& pred, int timeoutMs = 15000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            for (auto& e : client_->drainEvents())
                events_.push_back(std::move(e));
            if (pred())
                return true;
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            client_->waitForEvents(20);
        }
    }

    std::optional<RequestResult> result(std::uint64_t req) const {
        for (const auto& e : events_)
            if (auto* r = std::get_if<RequestCompleted>(&e))
                if (r->result.req == req)
                    return r->result;
        return std::nullopt;
    }

    // Sends a request that must be acknowledged with ok.
    void expectOk(const remotewm::Result<std::uint64_t>& req, const char* what) {
        ASSERT_TRUE(req) << what << ": " << req.error().message;
        ASSERT_TRUE(until([&] { return result(*req).has_value(); })) << what << ": no result";
        EXPECT_TRUE(result(*req)->ok) << what << ": " << result(*req)->error;
    }

    void type(RemoteWindowId id, std::uint32_t keysym) {
        expectOk(client_->sendKey(id, KeyInput{keysym, true, 0}), "key down");
        expectOk(client_->sendKey(id, KeyInput{keysym, false, 0}), "key up");
    }

    std::string tempFile(const std::string& name) {
        const std::string f = ::testing::TempDir() + "/remotewm_pw_" + std::to_string(getpid()) + "_" + name;
        unlink(f.c_str());
        files_.push_back(f);
        return f;
    }
    static std::string slurp(const std::string& path) {
        std::ifstream f(path);
        return std::string(std::istreambuf_iterator<char>(f), {});
    }

    std::string dump() const {
        std::string s;
        for (const auto& t : client_->windows()) {
            const auto sf = sink_.get(t.window.id);
            s += std::to_string(t.window.id) + " '" + t.window.title + "' " + std::to_string(t.window.rect.x) + "," +
                 std::to_string(t.window.rect.y) + " " + std::to_string(t.window.rect.w) + "x" +
                 std::to_string(t.window.rect.h) + (t.window.state.focused ? " focused" : "") +
                 (t.window.state.occluded ? " occluded" : "") +
                 (t.role == SurfaceRole::ChildSurface ? " child-of " + std::to_string(t.attachedTo) : "") +
                 " | stream " + std::to_string(sf.w) + "x" + std::to_string(sf.h) + " gen " +
                 std::to_string(sf.generation) + " frames " + std::to_string(sf.frames) + " (full " +
                 std::to_string(sf.fullFrames) + ", damaged px " + std::to_string(sf.damagedPixels) + ") green " +
                 std::to_string(share(sf).green) + " red " + std::to_string(share(sf).red) + "\n";
        }
        return s;
    }

    RecordingSink sink_;
    std::unique_ptr<AgentClient> client_;
    std::vector<AgentClientEvent> events_;
    std::string sock_;
    std::vector<std::string> files_;
};

}  // namespace remotewm::seamless::testing_support
