// In-memory HostBackend for tests: a scripted desktop whose windows, pixels, catalogue and statistics the test
// controls, recording every request the engine makes. Thread-safe: the engine thread calls the backend while
// the test thread changes the desktop (changeWindows) and inspects the call log.
#pragma once
#include <poll.h>
#include <cstring>
#include <optional>
#include <span>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "remotewm/host/backend.h"
#include "remotewm/host/image.h"

namespace remotewm::host::test {

class FakeBackend : public HostBackend {
public:
    std::atomic<std::uint8_t> sharing{0};
    std::atomic<std::uint32_t> revision{1};
    std::atomic<bool> playOnce{false};
    std::uint8_t sharingPermissions() const override { return sharing; }
    std::uint32_t clipboardSequence() const override { return revision; }
    std::uint8_t clipboardFormat() const override { return seamless::DesktopPacket::Text; }
    std::string readClipboard(std::uint32_t seq, std::uint8_t) override { return seq == revision ? "copied" : ""; }
    bool writeClipboard(std::uint8_t, const std::string& data) override {
        if (data != "pasted") return false;
        ++revision;
        return true;
    }
    std::string pollPlayback(bool active) override {
        return active && playOnce.exchange(false) ? std::string(1920, 'a') : std::string{};
    }
    std::atomic<unsigned> linksOpened{0};
    bool openWebLink(std::string_view url) override {
        if (url != "https://example.org/") return false;
        ++linksOpened;
        return true;
    }
    std::atomic<unsigned> microphoneBytes{0};
    void receiveMicrophone(std::string_view bytes) override { microphoneBytes += static_cast<unsigned>(bytes.size()); }
    std::atomic<bool> appOnce{false};
    std::string pollProcessPlayback(const seamless::RemoteWindow& w, bool& failed) override {
        failed = w.pid != 501;
        return appOnce.exchange(false) ? std::string(480, 'p') : std::string{};
    }
    std::string fileRoot;
    std::string dropped;
    std::string fileDropDirectory() const override { return fileRoot; }
    std::string dropFiles(const seamless::RemoteWindow& w, seamless::Point pt,
                          const std::vector<std::string>& paths) override {
        if (w.id != 101 || pt.x != 12 || pt.y != 16 || paths.size() != 1)
            return "wrong_target";
        dropped = paths.front();
        return {};
    }
    std::vector<std::string> catchFileDrag(const seamless::RemoteWindow&) override {
        return dropped.empty() ? std::vector<std::string>{} : std::vector<std::string>{dropped};
    }
    FakeBackend() {
        int fds[2];
        if (::pipe(fds) == 0) { wakeRead_ = fds[0]; wakeWrite_ = fds[1]; }
    }
    ~FakeBackend() override {
        ::close(wakeRead_);
        ::close(wakeWrite_);
    }

    // ---- test side ----
    BackendCapabilities caps = [] {
        BackendCapabilities c;
        c.focus = c.raise = c.close = c.minimise = c.moveResize = c.nativeMaximise = true;
        c.capture = c.cursor = c.input = c.icons = c.apps = c.stats = true;
        return c;
    }();
    seamless::Rect area{0, 0, 1920, 1040};

    // Adds or replaces a window (bottom-to-top order = insertion order). Pixels: a solid colour per window.
    void putWindow(const seamless::RemoteWindow& w, std::uint32_t color = 0xff336699) {
        std::lock_guard lock(m_);
        auto it = std::find_if(windows_.begin(), windows_.end(), [&](const auto& x) { return x.id == w.id; });
        if (it != windows_.end()) *it = w;
        else windows_.push_back(w);
        if (!colors_.contains(w.id)) colors_[w.id] = color;
        changed();
    }
    void removeWindow(seamless::RemoteWindowId id) {
        std::lock_guard lock(m_);
        std::erase_if(windows_, [&](const auto& x) { return x.id == id; });
        changed();
    }
    // Paints a rect of a window with a colour (window-local pixels); the next capture shows it.
    void paint(seamless::RemoteWindowId id, seamless::Rect r, std::uint32_t color) {
        std::lock_guard lock(m_);
        patches_[id].push_back({r, color});
    }
    void setFocus(seamless::RemoteWindowId id) {
        std::lock_guard lock(m_);
        for (auto& w : windows_) w.state.focused = w.id == id;
        changed();
    }
    std::vector<std::string> calls() const {
        std::lock_guard lock(m_);
        return calls_;
    }
    bool called(const std::string& prefix) const {
        std::lock_guard lock(m_);
        return std::any_of(calls_.begin(), calls_.end(), [&](const auto& c) { return c.starts_with(prefix); });
    }
    std::vector<seamless::RemoteWindow> windows() const {
        std::lock_guard lock(m_);
        return windows_;
    }
    std::vector<std::string> awareness() const {
        std::lock_guard lock(m_);
        return awareness_;
    }
    std::atomic<int> captures{0};
    std::size_t appCount = 300;  // enough to need several pages

    // ---- HostBackend ----
    std::string agentName() const override { return "remotewm-host/test (fake)"; }
    BackendCapabilities capabilities() const override { return caps; }
    void wait(std::span<const WaitSocket> sockets, int timeoutMs) override {
        std::vector<pollfd> fds;
        fds.push_back({wakeRead_, POLLIN, 0});
        for (const auto& s : sockets)
            fds.push_back({static_cast<int>(s.socket), static_cast<short>((s.read ? POLLIN : 0) | (s.write ? POLLOUT : 0)), 0});
        ::poll(fds.data(), fds.size(), timeoutMs);
        if (fds[0].revents & POLLIN) {
            char buf[64];
            (void)!::read(wakeRead_, buf, sizeof buf);
        }
    }
    void wake() override { (void)!::write(wakeWrite_, "x", 1); }
    bool takeWindowsChanged() override { return changed_.exchange(false); }

    seamless::DesktopSnapshot snapshot() override {
        std::lock_guard lock(m_);
        seamless::DesktopSnapshot s;
        s.desktopWidth = 1920;
        s.desktopHeight = 1080;
        s.windows = windows_;
        return s;
    }
    seamless::Rect workArea() override { return area; }

    std::string focus(const seamless::RemoteWindow& w) override { return act("focus", w, [&](seamless::RemoteWindow& x) { focusLocked(x.id); x.state.minimised = false; }); }
    std::string raise(const seamless::RemoteWindow& w) override { return act("raise", w, [](seamless::RemoteWindow&) {}); }
    std::string close(const seamless::RemoteWindow& w) override {
        std::lock_guard lock(m_);
        calls_.push_back("close " + std::to_string(w.id));
        std::erase_if(windows_, [&](const auto& x) { return x.id == w.id; });
        changed();
        return {};
    }
    std::string minimise(const seamless::RemoteWindow& w) override { return act("minimise", w, [](seamless::RemoteWindow& x) { x.state.minimised = true; }); }
    std::string maximise(const seamless::RemoteWindow& w) override {
        return act("maximise", w, [&](seamless::RemoteWindow& x) {
            restore_[x.id] = x.rect;
            x.state.maximised = true;
            x.rect = seamless::Rect{area.x + x.frame.left, area.y + x.frame.top, area.w - x.frame.left - x.frame.right, area.h - x.frame.top - x.frame.bottom};
        });
    }
    std::string restore(const seamless::RemoteWindow& w) override {
        return act("restore", w, [&](seamless::RemoteWindow& x) {
            x.state.maximised = false;
            if (auto it = restore_.find(x.id); it != restore_.end()) x.rect = it->second;
        });
    }
    std::string setFullscreen(const seamless::RemoteWindow&, bool) override { return "unsupported"; }
    std::string setClientRect(const seamless::RemoteWindow& w, seamless::Size size, std::optional<seamless::Point> pos) override {
        return act("rect", w, [&](seamless::RemoteWindow& x) {
            x.state.maximised = false;
            x.rect.w = size.w;
            x.rect.h = size.h;
            if (pos) { x.rect.x = pos->x; x.rect.y = pos->y; }
        }, " " + std::to_string(size.w) + "x" + std::to_string(size.h));
    }

    std::optional<seamless::WindowIcon> windowIcon(const seamless::RemoteWindow& w) override {
        if (w.iconSerial == 0) return std::nullopt;
        seamless::WindowIcon icon;
        icon.serial = w.iconSerial;
        icon.width = icon.height = 16;
        icon.argb.assign(16 * 16 * 4, 0x80);
        return icon;
    }
    std::vector<seamless::AppEntry> appCatalogue() override {
        std::vector<seamless::AppEntry> out;
        Image img{8, 8, std::vector<std::uint8_t>(8 * 8 * 4, 0xc0)};
        const auto png = encodePng(img);
        for (std::size_t i = 0; i < appCount; ++i) {
            seamless::AppEntry a;
            a.id = "app-" + std::to_string(i) + ".desktop";
            a.name = "App " + std::to_string(i);
            a.categories = {"Utility"};
            a.iconFormat = seamless::IconFormat::Png;
            a.iconWidth = a.iconHeight = 8;
            a.icon = png;
            out.push_back(std::move(a));
        }
        return out;
    }
    std::string launch(std::string_view id) override {
        std::lock_guard lock(m_);
        calls_.push_back("launch " + std::string(id));
        if (!id.starts_with("app-")) return "unknown_app";
        seamless::RemoteWindow w;
        w.id = 9000 + windows_.size();
        w.title = std::string(id);
        w.rect = {100, 100, 320, 200};
        w.desktopFile = std::string(id);
        windows_.push_back(w);
        changed();
        return {};
    }
    seamless::HostStats hostStats() override {
        seamless::HostStats s;
        s.load1 = 0.5;
        s.cpus = 4;
        s.memTotal = 8ull << 30;
        s.memAvailable = 4ull << 30;
        s.uptimeSeconds = 1234;
        s.hostname = "fakehost";
        return s;
    }
    CpuTimes cpuTimes() override {
        cpuTick_ += 100;
        return CpuTimes{cpuTick_ / 4, cpuTick_, true};  // 25 % busy
    }

    std::optional<CapturedWindow> captureWindow(const seamless::RemoteWindow& w) override {
        ++captures;
        std::lock_guard lock(m_);
        auto it = std::find_if(windows_.begin(), windows_.end(), [&](const auto& x) { return x.id == w.id; });
        if (it == windows_.end() || it->rect.w <= 0 || it->rect.h <= 0) return std::nullopt;
        CapturedWindow c;
        c.width = it->rect.w;
        c.height = it->rect.h;
        c.bgra.resize(static_cast<std::size_t>(c.width) * static_cast<std::size_t>(c.height) * 4);
        auto fill = [&](seamless::Rect r, std::uint32_t color) {
            r = seamless::intersect(r, seamless::Rect{0, 0, c.width, c.height});
            for (std::int32_t y = r.y; y < r.y + r.h; ++y)
                for (std::int32_t x = r.x; x < r.x + r.w; ++x)
                    std::memcpy(c.bgra.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(c.width) + static_cast<std::size_t>(x)) * 4, &color, 4);
        };
        fill({0, 0, c.width, c.height}, colors_[w.id]);
        for (const auto& [r, color] : patches_[w.id]) fill(r, color);
        return c;
    }
    std::optional<seamless::CursorImage> cursorImage(std::uint32_t known) override {
        if (known == 7) return std::nullopt;
        seamless::CursorImage c;
        c.serial = 7;
        c.width = c.height = 4;
        c.bgra.assign(64, std::byte{0xff});
        return c;
    }

    std::string pointer(const seamless::RemoteWindow& w, const seamless::PointerInput& in) override {
        std::lock_guard lock(m_);
        calls_.push_back("pointer " + std::to_string(w.id) + " " + std::to_string(static_cast<int>(in.action)) + " " +
                         std::to_string(in.x) + "," + std::to_string(in.y));
        if (in.action == seamless::PointerInput::Action::ButtonDown && !w.state.overrideRedirect) focusLocked(w.id);
        return {};
    }
    std::string key(const seamless::RemoteWindow& w, const seamless::KeyInput& in) override {
        std::lock_guard lock(m_);
        calls_.push_back("key " + std::to_string(w.id) + " " + std::to_string(in.keysym) + (in.down ? " down" : " up"));
        if (in.down) focusLocked(w.id);
        return {};
    }
    void releaseKeys() override {
        std::lock_guard lock(m_);
        calls_.push_back("releaseKeys");
    }
    void releaseButtons() override {
        std::lock_guard lock(m_);
        calls_.push_back("releaseButtons");
    }
    void controllersChanged(const std::vector<std::string>& names) override {
        std::lock_guard lock(m_);
        awareness_ = names;
    }

private:
    void changed() {
        changed_ = true;
        wake();
    }
    void focusLocked(seamless::RemoteWindowId id) {
        for (auto& x : windows_) x.state.focused = x.id == id;
        changed();
    }
    template <typename F>
    std::string act(const char* what, const seamless::RemoteWindow& w, F&& f, const std::string& extra = {}) {
        std::lock_guard lock(m_);
        calls_.push_back(std::string(what) + " " + std::to_string(w.id) + extra);
        auto it = std::find_if(windows_.begin(), windows_.end(), [&](const auto& x) { return x.id == w.id; });
        if (it == windows_.end()) return "not_found";
        f(*it);
        changed();
        return {};
    }

    mutable std::mutex m_;
    std::vector<seamless::RemoteWindow> windows_;
    std::map<seamless::RemoteWindowId, std::uint32_t> colors_;
    std::map<seamless::RemoteWindowId, std::vector<std::pair<seamless::Rect, std::uint32_t>>> patches_;
    std::map<seamless::RemoteWindowId, seamless::Rect> restore_;
    std::vector<std::string> calls_, awareness_;
    std::atomic<bool> changed_{true};
    std::uint64_t cpuTick_ = 0;
    int wakeRead_ = -1, wakeWrite_ = -1;
};

}  // namespace remotewm::host::test
