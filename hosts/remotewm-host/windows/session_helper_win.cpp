// `remotewm-host.exe --stream-helper` (ADR 0014): the RemoteWM Host Service's stream sender in the active console
// session, running as SYSTEM so that it may capture and drive the secure desktop (lock / logon screen, UAC consent,
// the Ctrl+Alt+Del screen). Started by the service per start_stream (service_win.cpp), never by people.
//
//   ctl-in  (from the service): one record (magic, session secret, UDP port, max fps, unlock, codec, controller name);
//           EOF later = stop.
//   ctl-out (to the service):   "READY <port> <w> <h> <codec> <capture>" | "FAIL <reason>", then "SAS" (Ctrl+Alt+Del
//           asked for), "CONSOLE <state>" per change, "END <reason>".
//
// The capture and the injector threads follow the input desktop (attachThreadToInputDesktop). The console state goes to
// the controller in every stream Status (libs/stream kStatus* bits). A controller without scope `unlock` gets a neutral
// placeholder instead of the secure desktop and its input is dropped there. An always-on-top banner on the streamed
// desktop says who can see and control it, also on the lock / logon screen.
#include <winsock2.h>
#include <windows.h>
#include <timeapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

#include "remotewm/base/log.h"
#include "remotewm/host/net.h"
#include "remotewm/stream/udp_transport.h"
#include "remotewm/stream/wire.h"
#include "service_win.h"
#include "stream_win.h"

namespace remotewm::host::win {
namespace {

constexpr const char* kLog = "host.helper";

bool readExact(HANDLE h, void* buf, DWORD size) {
    auto* p = static_cast<char*>(buf);
    while (size > 0) {
        DWORD n = 0;
        if (!::ReadFile(h, p, size, &n, nullptr) || n == 0) return false;
        p += n;
        size -= n;
    }
    return true;
}

class Out {
public:
    explicit Out(HANDLE h) : h_(h) {}
    void line(const std::string& s) {
        std::lock_guard lk(m_);
        const std::string l = s + "\n";
        DWORD n = 0;
        ::WriteFile(h_, l.data(), static_cast<DWORD>(l.size()), &n, nullptr);
    }

private:
    HANDLE h_;
    std::mutex m_;
};

DWORD mySession() {
    DWORD s = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &s);
    return s;
}

// Console state from the input desktop's name and the session's WTS state.
std::uint8_t consoleFlagsNow(bool unlock) {
    const std::wstring desk = inputDesktopName();
    const bool secure = desk != L"Default";
    bool noUser = false, locked = false;
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (::WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, mySession(), WTSSessionInfoEx, reinterpret_cast<LPWSTR*>(&info), &bytes) &&
        info) {
        if (info->Level == 1) {
            noUser = info->Data.WTSInfoExLevel1.UserName[0] == 0;
            locked = info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK;
        }
        ::WTSFreeMemory(info);
    }
    std::uint8_t f = 0;
    if (secure) f |= stream::kStatusSecureDesktop;
    if (noUser) f |= stream::kStatusNoUser;
    if (locked && !noUser) f |= stream::kStatusLocked;
    if ((secure || noUser || locked) && !unlock) f |= stream::kStatusWithheld;
    return f;
}

// A neutral frame instead of the secure desktop, for a controller without `unlock`.
void renderPlaceholder(std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t h) {
    px.assign(std::size_t{w} * h * 4, 0);
    HDC dc = ::CreateCompatibleDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = static_cast<LONG>(w);
    bi.bmiHeader.biHeight = -static_cast<LONG>(h);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = dc ? ::CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (bmp && bits) {
        HGDIOBJ old = ::SelectObject(dc, bmp);
        RECT r{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        HBRUSH bg = ::CreateSolidBrush(RGB(32, 36, 44));
        ::FillRect(dc, &r, bg);
        ::DeleteObject(bg);
        HFONT font = ::CreateFontW(-std::max<int>(14, static_cast<int>(h) / 40), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0,
                                   CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ oldFont = ::SelectObject(dc, font);
        ::SetBkMode(dc, TRANSPARENT);
        ::SetTextColor(dc, RGB(220, 224, 230));
        const wchar_t* text =
            L"This computer is showing its lock or sign-in screen.\n\nThis controller was not granted scope \"unlock\", so the "
            L"sign-in screen is not shown and input is not passed on.";
        RECT t{static_cast<LONG>(w / 8), static_cast<LONG>(h / 3), static_cast<LONG>(w - w / 8), static_cast<LONG>(h - h / 4)};
        ::DrawTextW(dc, text, -1, &t, DT_CENTER | DT_WORDBREAK);
        ::SelectObject(dc, oldFont);
        ::DeleteObject(font);
        ::GdiFlush();
        std::memcpy(px.data(), bits, px.size());
        ::SelectObject(dc, old);
    }
    if (bmp) ::DeleteObject(bmp);
    if (dc) ::DeleteDC(dc);
}

// The DXGI / GDI capture, plus the console state and the withheld placeholder.
class ConsoleCapture final : public stream::CaptureSource {
public:
    ConsoleCapture(std::unique_ptr<stream::CaptureSource> inner, bool unlock, std::function<void(std::uint8_t)> onChange)
        : inner_(std::move(inner)), unlock_(unlock), onChange_(std::move(onChange)) {
        poll(true);
    }
    std::uint32_t width() const override { return inner_->width(); }
    std::uint32_t height() const override { return inner_->height(); }
    bool pump() override {
        poll(false);
        if (withheld_) return placeholderDirty_;
        return inner_->pump();
    }
    bool damagePending() const override { return withheld_ ? placeholderDirty_ : inner_->damagePending(); }
    std::uint64_t firstDamageNs() const override { return withheld_ ? placeholderNs_ : inner_->firstDamageNs(); }
    void markAllDamaged() override {
        inner_->markAllDamaged();
        placeholderDirty_ = true;
        placeholderNs_ = stream::nowNs();
    }
    std::vector<stream::Rect> capture(bool& full) override {
        if (!unlock_) poll(false);
        if (!withheld_) return inner_->capture(full);
        if (placeholder_.size() != std::size_t{width()} * height() * 4) renderPlaceholder(placeholder_, width(), height());
        full = true;
        placeholderDirty_ = false;
        placeholderNs_ = 0;
        return {};
    }
    const std::uint8_t* frame() const override { return withheld_ ? placeholder_.data() : inner_->frame(); }
    std::uint32_t stride() const override { return width() * 4; }
    std::optional<stream::CursorImage> takeCursorShape() override { return withheld_ ? std::nullopt : inner_->takeCursorShape(); }
    bool pointer(std::int32_t& x, std::int32_t& y) override { return !withheld_ && inner_->pointer(x, y); }
    bool cursorVisible() const override { return !withheld_ && inner_->cursorVisible(); }
    void wait(std::uint64_t timeoutNs, const stream::Waker& waker) override {
        timeoutNs = std::min<std::uint64_t>(timeoutNs, 200'000'000);  // poll the console state at least 5x/s
        if (!withheld_) return inner_->wait(timeoutNs, waker);
        WSAPOLLFD p{static_cast<SOCKET>(waker.fd()), POLLRDNORM, 0};
        ::WSAPoll(&p, 1, static_cast<int>(std::max<std::uint64_t>(1, timeoutNs / 1'000'000)));
    }
    std::string describe() const override { return inner_->describe() + " (host service, follows the input desktop)"; }
    bool geometryChanged() override {
        const bool g = inner_->geometryChanged();
        if (g) placeholder_.clear();
        return g;
    }
    std::uint8_t consoleFlags() const override { return flags_.load(); }

private:
    void poll(bool force) {
        const std::uint64_t now = stream::nowNs();
        std::uint8_t f = flags_.load();
        if (force || now - lastPollNs_ >= 200'000'000) {
            lastPollNs_ = now;
            f = consoleFlagsNow(unlock_);
        } else if (!unlock_) {
            // The input desktop can change between status polls. Use a fresh check when publishing restricted pixels.
            f &= ~(stream::kStatusSecureDesktop | stream::kStatusWithheld);
            if (inputDesktopName() != L"Default") f |= stream::kStatusSecureDesktop;
            if (f & (stream::kStatusSecureDesktop | stream::kStatusNoUser | stream::kStatusLocked))
                f |= stream::kStatusWithheld;
        }
        if (!force && f == flags_.load()) return;
        flags_ = f;
        const bool withheld = (f & stream::kStatusWithheld) != 0;
        if (withheld != withheld_ || force) {
            withheld_ = withheld;
            markAllDamaged();  // a full frame of whichever image is shown now
        }
        if (onChange_) onChange_(f);
    }

    std::unique_ptr<stream::CaptureSource> inner_;
    bool unlock_ = false;
    std::function<void(std::uint8_t)> onChange_;
    std::atomic<std::uint8_t> flags_{0};
    bool withheld_ = false, placeholderDirty_ = true;
    std::uint64_t lastPollNs_ = 0, placeholderNs_ = 0;
    std::vector<std::uint8_t> placeholder_;
};

// ---------------------------------------------------------------- awareness banner on the streamed desktop

constexpr const wchar_t* kBannerClass = L"RemoteWMHostServiceIndicator";
std::wstring gBannerText;

LRESULT CALLBACK bannerProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = ::BeginPaint(h, &ps);
        RECT r;
        ::GetClientRect(h, &r);
        HBRUSH bg = ::CreateSolidBrush(RGB(196, 84, 0));
        ::FillRect(dc, &r, bg);
        ::DeleteObject(bg);
        ::SetBkMode(dc, TRANSPARENT);
        ::SetTextColor(dc, RGB(255, 255, 255));
        HGDIOBJ old = ::SelectObject(dc, ::GetStockObject(DEFAULT_GUI_FONT));
        ::DrawTextW(dc, gBannerText.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        ::SelectObject(dc, old);
        ::EndPaint(h, &ps);
        return 0;
    }
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    return ::DefWindowProcW(h, msg, wp, lp);
}

HWND createBanner(bool secure) {
    HWND w = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, kBannerClass,
                               L"RemoteWM", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (!w) return nullptr;
    ::SetLayeredWindowAttributes(w, 0, 230, LWA_ALPHA);
    ::SetWindowDisplayAffinity(w, WDA_EXCLUDEFROMCAPTURE);  // seen at the machine, not in the stream
    HDC dc = ::GetDC(w);
    HGDIOBJ old = ::SelectObject(dc, ::GetStockObject(DEFAULT_GUI_FONT));
    SIZE ext{};
    ::GetTextExtentPoint32W(dc, gBannerText.c_str(), static_cast<int>(gBannerText.size()), &ext);
    ::SelectObject(dc, old);
    ::ReleaseDC(w, dc);
    const int bw = ext.cx + 32, bh = ext.cy + 12, sw = ::GetSystemMetrics(SM_CXSCREEN);
    // On the user's desktop below remotewm-host's own banner (seamless controllers), on the secure desktop at the top.
    ::SetWindowPos(w, HWND_TOPMOST, (sw - bw) / 2, secure ? 0 : bh + 4, bw, bh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return w;
}

void bannerLoop(const std::atomic<bool>& stop) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = bannerProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kBannerClass;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    ::RegisterClassW(&wc);
    HWND w = nullptr;
    std::wstring shownOn;
    while (!stop) {
        const std::wstring desk = inputDesktopName();
        if (!desk.empty() && desk != shownOn) {
            if (w) ::DestroyWindow(w);
            w = nullptr;
            MSG m;
            while (::PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) ::DispatchMessageW(&m);
            if (attachThreadToInputDesktop()) {
                w = createBanner(desk != L"Default");
                shownOn = desk;
            }
        }
        ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 300, QS_ALLINPUT);
        MSG m;
        while (::PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) ::DispatchMessageW(&m);
    }
    if (w) ::DestroyWindow(w);
}

// Process-lifetime: the detached watcher threads below may outlive runStreamHelper's frame by a moment.
std::atomic<bool> gStop{false};

}  // namespace

int runStreamHelper(HANDLE in, HANDLE outHandle) {
    setupFileLog(machineDataDir() / L"logs", L"remotewm-host-helper.log", "remotewm-host-helper");
    Out out(outHandle);
    using SetCtx = BOOL(WINAPI*)(HANDLE);
    if (auto fn = reinterpret_cast<SetCtx>(reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))))
        fn(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-4)));  // physical pixels for capture and SendInput
    net::init();

    // ---- the record from the service
    char magic[6];
    companion::tls::Bytes32 secret{};
    std::uint16_t port = 0;
    std::uint32_t maxFps = 60;
    std::uint8_t unlockByte = 0, n = 0;
    std::string codecName, controller;
    bool ok = readExact(in, magic, 6) && std::memcmp(magic, "RWMH1\n", 6) == 0 && readExact(in, secret.data(), 32) && readExact(in, &port, 2) &&
              readExact(in, &maxFps, 4) && readExact(in, &unlockByte, 1) && readExact(in, &n, 1);
    if (ok) {
        codecName.resize(n);
        ok = n == 0 || readExact(in, codecName.data(), n);
    }
    if (ok && (ok = readExact(in, &n, 1))) {
        controller.resize(n);
        ok = n == 0 || readExact(in, controller.data(), n);
    }
    if (!ok) {
        ::SecureZeroMemory(secret.data(), secret.size());
        out.line("FAIL bad configuration record");
        return 2;
    }
    const bool unlock = unlockByte != 0;
    for (char& c : controller)
        if (c < 0x20 || c >= 0x7f) c = '?';
    log::info(kLog, "starting", {{"session", static_cast<std::int64_t>(mySession())}, {"unlock", unlock}});

    const auto desktopAccess = unlock ? DesktopAccess::FollowInput : DesktopAccess::DefaultOnly;
    auto cap = openDesktopCapture(desktopAccess);
    if (!cap) {
        ::SecureZeroMemory(secret.data(), secret.size());
        out.line("FAIL desktop capture unavailable: " + cap.error().message);
        return 1;
    }
    std::uint8_t lastFlags = 0xff;
    std::mutex flagsMu;
    auto console = std::make_unique<ConsoleCapture>(std::move(cap->source), unlock, [&](std::uint8_t f) {
        std::lock_guard lk(flagsMu);
        if (f == lastFlags) return;
        lastFlags = f;
        out.line(std::string("CONSOLE ") + stream::consoleStateName(f));
        log::info(kLog, "console", {{"state", stream::consoleStateName(f)}});
    });
    auto t = stream::UdpTransport::listen("0.0.0.0", port, secret);
    ::SecureZeroMemory(secret.data(), secret.size());
    if (!t) {
        out.line("FAIL cannot listen for the stream: " + t.error().message);
        return 1;
    }
    auto codec = stream::parseCodecName(codecName);
    if (!codec || !stream::isTileCodec(*codec)) codec = stream::Codec::TilesZstd;  // no FFmpeg on Windows
    const std::string capture = cap->kind + (unlock ? "+secure-desktop" : "+service");
    out.line("READY " + std::to_string((*t)->localPort()) + " " + std::to_string(console->width()) + " " + std::to_string(console->height()) +
             " " + stream::codecName(*codec) + " " + capture);

    std::atomic<bool>& stop = gStop;
    // EOF on ctl-in = the service wants this session to end.
    std::thread([in] {
        char c;
        DWORD got = 0;
        while (::ReadFile(in, &c, 1, &got, nullptr) && got == 1) {
        }
        gStop = true;
    }).detach();
    // The console moved to another session (fast user switching, an RDP client took it): this helper's desktop is no
    // longer what the console shows. End; the controller re-arms and the service starts a helper in the new session.
    const DWORD session = mySession();
    std::thread([session] {
        while (!gStop) {
            if (::WTSGetActiveConsoleSessionId() != session) {
                log::info(kLog, "console_session_changed");
                gStop = true;
                break;
            }
            ::Sleep(500);
        }
    }).detach();
    gBannerText = L"RemoteWM: " + toWide(controller.empty() ? std::string("a controller") : controller) +
                  L" can see and control this screen";
    std::atomic<bool> bannerStop{false};
    std::thread banner([&bannerStop] { bannerLoop(bannerStop); });

    stream::SenderOptions opts;
    opts.enc.codec = *codec;
    opts.maxFps = std::max<std::uint32_t>(1, maxFps);
    opts.enc.fps = std::min<std::uint32_t>(opts.maxFps, 60);
    opts.sessionMode = true;
    opts.log = [](const std::string& line) { log::info(kLog, "sender", {{"detail", line}}); };
    InjectorOptions io;
    io.desktopAccess = desktopAccess;
    if (unlock) io.secureAttention = [&out] { out.line("SAS"); };
    ::timeBeginPeriod(1);
    DesktopInjector injector(cap->originX, cap->originY, io);
    const auto exit = stream::runSender(**t, *console, [&injector](const stream::InputEvent& e) { injector.inject(e); }, opts, stop);
    injector.finish();
    ::timeEndPeriod(1);
    stop = true;
    bannerStop = true;
    banner.join();
    log::info(kLog, "ended", {{"reason", stream::toString(exit)}, {"input", injector.stats()}});
    out.line(std::string("END ") + stream::toString(exit));
    return 0;
}

}  // namespace remotewm::host::win
