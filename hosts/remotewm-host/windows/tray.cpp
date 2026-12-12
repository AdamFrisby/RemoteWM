#include "tray.h"

#include <shellapi.h>
#include <mmsystem.h>
#include <array>
#include <cwctype>

#include <algorithm>
#include <cstring>

#include "remotewm/base/host_announcement.h"
#include "remotewm/base/log.h"

namespace remotewm::host::win {

// A virtual cable presents a render endpoint and a corresponding recording endpoint. Only
// offer known cable inputs, never the default output, built-in speakers or arbitrary speakers.
class MicrophoneSink {
    struct Block { WAVEHDR header{}; std::array<char, 1920> bytes{}; };
    std::array<Block, 4> blocks_{};
    HWAVEOUT device_{};
public:
    static std::wstring cableName(UINT index) {
        WAVEOUTCAPSW caps{};
        if (::waveOutGetDevCapsW(index, &caps, sizeof(caps)) != MMSYSERR_NOERROR) return {};
        std::wstring name(caps.szPname);
        std::wstring lower = name;
        for (auto& ch : lower) ch = static_cast<wchar_t>(std::towlower(ch));
        if (lower.starts_with(L"cable input (vb-audio") || lower.starts_with(L"voicemeeter input (vb-audio") ||
            lower.starts_with(L"line 1 (virtual audio cable")) return name;
        return {};
    }
    bool open(UINT index, const std::wstring& expected) {
        if (expected.empty() || cableName(index) != expected) return false;
        WAVEFORMATEX format{WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0};
        if (::waveOutOpen(&device_, index, &format, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) return false;
        for (auto& block : blocks_) {
            block.header.lpData = block.bytes.data();
            block.header.dwBufferLength = static_cast<DWORD>(block.bytes.size());
            if (::waveOutPrepareHeader(device_, &block.header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) return false;
        }
        return true;
    }
    ~MicrophoneSink() {
        if (!device_) return;
        ::waveOutReset(device_);
        for (auto& block : blocks_)
            if (block.header.dwFlags & WHDR_PREPARED)
                ::waveOutUnprepareHeader(device_, &block.header, sizeof(WAVEHDR));
        ::waveOutClose(device_);
    }
    bool play(std::string_view samples) {
        for (auto& block : blocks_) {
            if ((block.header.dwFlags & WHDR_INQUEUE) || samples.size() > block.bytes.size()) continue;
            std::memcpy(block.bytes.data(), samples.data(), samples.size());
            block.header.dwBufferLength = static_cast<DWORD>(samples.size());
            return ::waveOutWrite(device_, &block.header, sizeof(WAVEHDR)) == MMSYSERR_NOERROR;
        }
        return true;  // late audio is discarded
    }
};

void Tray::receiveMicrophone(std::string_view samples) {
    if (!microphone_ || !(sharing_ & 4)) return;
    if (!microphone_->play(samples)) {
        sharing_ &= 0xfbu;
        microphone_.reset();
        updateBanner();
    }
}

namespace {
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kIconId = 1;
enum : UINT { kMenuEnrol = 100, kMenuLogs, kMenuQuit, kMenuAdvertise, kShareClipboard, kShareSound, kStopMic, kWebLinks, kCable = 200 };
constexpr UINT_PTR kAdvertiseTimer = 42;

bool announce(std::uint16_t port) {
    const SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return false;
    const BOOL enabled = TRUE;
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = INADDR_BROADCAST;
    dest.sin_port = htons(discovery::kPort);
    const auto data = discovery::announcement(port);
    const bool sent = ::setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&enabled), sizeof enabled) == 0 &&
        ::sendto(sock, data.data(), static_cast<int>(data.size()), 0,
                 reinterpret_cast<const sockaddr*>(&dest), sizeof dest) == static_cast<int>(data.size());
    ::closesocket(sock);
    return sent;
}

const wchar_t* kClass = L"RemoteWMHostTrayWindow";
const wchar_t* kBannerClass = L"RemoteWMHostIndicator";

void copyTo(wchar_t* dst, std::size_t cap, const std::wstring& src) {
    const std::size_t n = std::min(cap - 1, src.size());
    std::memcpy(dst, src.data(), n * sizeof(wchar_t));
    dst[n] = 0;
}
}  // namespace

Tray::Tray(std::function<void()> onQuit, std::function<std::string()> onEnrol) : onQuit_(std::move(onQuit)), onEnrol_(std::move(onEnrol)) {}

Tray::~Tray() {
    if (added_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof nid;
        nid.hWnd = hwnd_;
        nid.uID = kIconId;
        ::Shell_NotifyIconW(NIM_DELETE, &nid);
    }
    if (banner_) ::DestroyWindow(banner_);
    if (hwnd_) ::DestroyWindow(hwnd_);
    if (idle_) ::DestroyIcon(idle_);
    if (active_) ::DestroyIcon(active_);
}

// A 32x32 icon drawn in code (no resource files): a rounded square with a window glyph; orange when active.
HICON Tray::makeIcon(bool active) {
    constexpr int S = 32;
    std::vector<std::uint32_t> px(S * S, 0);
    const std::uint32_t bg = active ? 0xffe8772eu : 0xff4a6e8au, fg = 0xffffffffu;
    for (int y = 0; y < S; ++y)
        for (int x = 0; x < S; ++x) {
            const int dx = std::max({0, 4 - x, x - (S - 5)}), dy = std::max({0, 4 - y, y - (S - 5)});
            if (dx * dx + dy * dy <= 16) px[static_cast<std::size_t>(y * S + x)] = bg;
        }
    for (int y = 8; y < 24; ++y)
        for (int x = 7; x < 25; ++x)
            if (y == 8 || y == 9 || y == 23 || x == 7 || x == 24) px[static_cast<std::size_t>(y * S + x)] = fg;
    if (active)
        for (int y = 14; y < 20; ++y)
            for (int x = 13; x < 19; ++x) px[static_cast<std::size_t>(y * S + x)] = fg;
    BITMAPV5HEADER bh{};
    bh.bV5Size = sizeof bh;
    bh.bV5Width = S;
    bh.bV5Height = -S;
    bh.bV5Planes = 1;
    bh.bV5BitCount = 32;
    bh.bV5Compression = BI_BITFIELDS;
    bh.bV5RedMask = 0x00ff0000;
    bh.bV5GreenMask = 0x0000ff00;
    bh.bV5BlueMask = 0x000000ff;
    bh.bV5AlphaMask = 0xff000000;
    void* bits = nullptr;
    HDC dc = ::GetDC(nullptr);
    HBITMAP color = ::CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bh), DIB_RGB_COLORS, &bits, nullptr, 0);
    ::ReleaseDC(nullptr, dc);
    if (!color) return ::LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
    std::memcpy(bits, px.data(), px.size() * 4);
    HBITMAP mask = ::CreateBitmap(S, S, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = mask;
    HICON icon = ::CreateIconIndirect(&ii);
    ::DeleteObject(color);
    ::DeleteObject(mask);
    return icon;
}

bool Tray::create() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = &Tray::wndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    ::RegisterClassExW(&wc);
    // A hidden top-level window (not message-only: it must receive TaskbarCreated after an Explorer restart).
    hwnd_ = ::CreateWindowExW(WS_EX_TOOLWINDOW, kClass, L"RemoteWM Host", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, this);
    if (!hwnd_) return false;
    taskbarCreated_ = ::RegisterWindowMessageW(L"TaskbarCreated");
    idle_ = makeIcon(false);
    active_ = makeIcon(true);
    update(false, {});
    return added_;
}

void Tray::setControllers(const std::vector<std::string>& names) {
    std::string newcomer;
    for (const auto& n : names)
        if (std::count(names.begin(), names.end(), n) > std::count(names_.begin(), names_.end(), n)) newcomer = n;
    const bool more = names.size() > names_.size();
    if (names != names_ || names.size() != 1) sharing_ = 0;
    if (!(sharing_ & 4)) microphone_.reset();
    names_ = names;
    update(more, newcomer);
    updateBanner();
}

// The banner: click-through (WS_EX_TRANSPARENT | WS_EX_LAYERED), never activated, above everything, not in the task
// bar or Alt+Tab. remotewm-host never reports its own windows to controllers, and PrintWindow captures only the target
// window, so the banner never shows up in streams.
void Tray::updateBanner() {
    if (names_.empty()) {
        if (banner_) ::ShowWindow(banner_, SW_HIDE);
        return;
    }
    std::string who;
    for (std::size_t i = 0; i < names_.size(); ++i) who += (i ? ", " : "") + names_[i];
    bannerText_ = toWide("RemoteWM: " + who + (names_.size() == 1 ? " is" : " are") + " connected and can see and control this desktop");
    if (sharing_ & 1) bannerText_ += L" | Clipboard shared";
    if (sharing_ & 8) bannerText_ += L" | Web links enabled";
    if (sharing_ & 4) bannerText_ += L" | Controller microphone enabled";
    if (sharing_ & 2) bannerText_ += L" | Desktop sound shared";
    if (!banner_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = &Tray::bannerProc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kBannerClass;
        wc.hCursor = ::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        ::RegisterClassExW(&wc);
        banner_ = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, kBannerClass, L"RemoteWM Host",
                                    WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, this);
        if (!banner_) return;
        ::SetLayeredWindowAttributes(banner_, 0, 225, LWA_ALPHA);
    }
    HDC dc = ::GetDC(banner_);
    HFONT font = static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
    HGDIOBJ old = ::SelectObject(dc, font);
    SIZE ext{};
    ::GetTextExtentPoint32W(dc, bannerText_.c_str(), static_cast<int>(bannerText_.size()), &ext);
    ::SelectObject(dc, old);
    ::ReleaseDC(banner_, dc);
    RECT work{};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int w = std::min<int>(ext.cx + 32, work.right - work.left), h = ext.cy + 12;
    ::SetWindowPos(banner_, HWND_TOPMOST, work.left + (work.right - work.left - w) / 2, work.top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ::InvalidateRect(banner_, nullptr, TRUE);
}

LRESULT CALLBACK Tray::bannerProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) ::SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    auto* self = reinterpret_cast<Tray*>(::GetWindowLongPtrW(h, GWLP_USERDATA));
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_PAINT && self) {
        PAINTSTRUCT ps;
        HDC dc = ::BeginPaint(h, &ps);
        RECT rc;
        ::GetClientRect(h, &rc);
        HBRUSH bg = ::CreateSolidBrush(RGB(0xe8, 0x77, 0x2e));
        ::FillRect(dc, &rc, bg);
        ::DeleteObject(bg);
        ::SetBkMode(dc, TRANSPARENT);
        ::SetTextColor(dc, RGB(255, 255, 255));
        HGDIOBJ old = ::SelectObject(dc, ::GetStockObject(DEFAULT_GUI_FONT));
        ::DrawTextW(dc, self->bannerText_.c_str(), static_cast<int>(self->bannerText_.size()), &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        ::SelectObject(dc, old);
        ::EndPaint(h, &ps);
        return 0;
    }
    return ::DefWindowProcW(h, msg, wp, lp);
}

void Tray::update(bool notify, const std::string& newcomer) {
    if (!hwnd_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof nid;
    nid.hWnd = hwnd_;
    nid.uID = kIconId;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    nid.uCallbackMessage = kTrayMessage;
    nid.hIcon = names_.empty() ? idle_ : active_;
    std::string tip = "RemoteWM Host - ";
    if (names_.empty()) tip += "no controller connected";
    else {
        tip += std::to_string(names_.size()) + (names_.size() == 1 ? " controller connected: " : " controllers connected: ");
        for (std::size_t i = 0; i < names_.size(); ++i) tip += (i ? ", " : "") + names_[i];
    }
    copyTo(nid.szTip, std::size(nid.szTip), toWide(tip));
    if (notify) {
        nid.uFlags |= NIF_INFO;
        nid.dwInfoFlags = NIIF_WARNING;
        copyTo(nid.szInfoTitle, std::size(nid.szInfoTitle), L"RemoteWM controller connected");
        copyTo(nid.szInfo, std::size(nid.szInfo),
               toWide((newcomer.empty() ? std::string("A controller") : "\"" + newcomer + "\"") +
                      " is connected to this computer through RemoteWM Host and can see and control your windows."));
    }
    if (!added_) {
        added_ = ::Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
        if (added_) {
            nid.uVersion = NOTIFYICON_VERSION_4;
            ::Shell_NotifyIconW(NIM_SETVERSION, &nid);
        }
    } else {
        ::Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
}

void Tray::showMenu() {
    HMENU menu = ::CreatePopupMenu();
    std::wstring status = names_.empty() ? L"No controller connected" : toWide(std::to_string(names_.size()) + " controller(s) connected");
    ::AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, status.c_str());
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, kMenuEnrol, L"Show enrolment code...");
    if (discoveryPort_)
        ::AppendMenuW(menu, MF_STRING, kMenuAdvertise, L"Show code and announce on LAN for 2 minutes...");
    std::vector<std::pair<UINT, std::wstring>> cables;
    if (names_.size() == 1) {
        ::AppendMenuW(menu, MF_STRING | ((sharing_ & 1) ? MF_CHECKED : 0), kShareClipboard,
                      L"Share new clipboard items until disconnect");
        ::AppendMenuW(menu, MF_STRING | ((sharing_ & 2) ? MF_CHECKED : 0), kShareSound,
                      L"Share all desktop playback until disconnect");
        ::AppendMenuW(menu, MF_STRING | ((sharing_ & 8) ? MF_CHECKED : 0), kWebLinks,
                      L"Allow opening web links until disconnect");
        if (microphone_) {
            ::AppendMenuW(menu, MF_STRING, kStopMic, L"Stop receiving controller microphone");
        } else {
            for (UINT i = 0; i < ::waveOutGetNumDevs(); ++i) {
                auto name = MicrophoneSink::cableName(i);
                if (name.empty()) continue;
                auto title = L"Allow controller microphone on " + name;
                ::AppendMenuW(menu, MF_STRING, kCable + cables.size(), title.c_str());
                cables.emplace_back(i, name);
            }
            if (cables.empty()) ::AppendMenuW(menu, MF_GRAYED, 0, L"Controller microphone requires a virtual cable");
        }
    }
    ::AppendMenuW(menu, MF_STRING, kMenuLogs, L"Open log folder");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, kMenuQuit, L"Quit RemoteWM Host");
    POINT pt;
    ::GetCursorPos(&pt);
    ::SetForegroundWindow(hwnd_);
    const UINT cmd = static_cast<UINT>(::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr));
    ::DestroyMenu(menu);
    if (cmd == kStopMic || (cmd >= kCable && cmd - kCable < cables.size() && names_.size() == 1)) {
        sharing_ &= 0xfbu;
        microphone_.reset();
        if (cmd != kStopMic) {
            auto sink = std::make_unique<MicrophoneSink>();
            const auto& [index, name] = cables[cmd - kCable];
            if (sink->open(index, name)) {
                microphone_ = std::move(sink);
                sharing_ |= 4;
            } else {
                ::MessageBoxW(hwnd_, L"Could not open the selected virtual cable.", L"RemoteWM", MB_OK | MB_ICONWARNING);
            }
        }
        updateBanner();
    } else if ((cmd == kShareClipboard || cmd == kShareSound || cmd == kWebLinks) && names_.size() == 1) {
        sharing_ ^= cmd == kShareClipboard ? 1 : cmd == kShareSound ? 2 : 8;
        updateBanner();
    } else if (cmd == kMenuQuit && onQuit_) onQuit_();
    else if (cmd == kMenuLogs) ::ShellExecuteW(nullptr, L"open", (dataDir() / L"logs").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    else if ((cmd == kMenuEnrol || cmd == kMenuAdvertise) && onEnrol_) {
        std::string text = onEnrol_();
        if (cmd == kMenuAdvertise && discoveryPort_ && !text.starts_with("Error:")) {
            if (announce(discoveryPort_) && ::SetTimer(hwnd_, kAdvertiseTimer, 2000, nullptr)) {
                advertiseUntil_ = ::GetTickCount64() + 120000;
                text += "\n\nAnnouncing this Host on the local network for two minutes or until you close this dialog.";
            } else {
                text += "\n\nLAN announcement unavailable. Enter the address manually.";
            }
        }
        ::MessageBoxW(hwnd_, toWide(text).c_str(), L"RemoteWM Host - enrol a controller", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        advertiseUntil_ = 0;
        ::KillTimer(hwnd_, kAdvertiseTimer);
    }
}

LRESULT Tray::handle(UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == kAdvertiseTimer) {
        if (::GetTickCount64() < advertiseUntil_)
            announce(discoveryPort_);
        else
            ::KillTimer(hwnd_, kAdvertiseTimer);
        return 0;
    }
    if (msg == taskbarCreated_ && taskbarCreated_) {  // Explorer restarted: add the icon again
        added_ = false;
        update(false, {});
        return 0;
    }
    if (msg == kTrayMessage) {
        const UINT ev = LOWORD(lp);
        if (ev == WM_CONTEXTMENU || ev == WM_RBUTTONUP || ev == NIN_SELECT || ev == NIN_KEYSELECT) showMenu();
        return 0;
    }
    if (msg == WM_CLOSE) {  // `remotewm-host --uninstall` / a second instance asks us to quit
        if (onQuit_) onQuit_();
        return 0;
    }
    if (msg == WM_ENDSESSION && wp) {
        if (onQuit_) onQuit_();
        return 0;
    }
    return ::DefWindowProcW(hwnd_, msg, wp, lp);
}

LRESULT CALLBACK Tray::wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* self = static_cast<Tray*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        ::SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = h;
    }
    auto* self = reinterpret_cast<Tray*>(::GetWindowLongPtrW(h, GWLP_USERDATA));
    return self ? self->handle(msg, wp, lp) : ::DefWindowProcW(h, msg, wp, lp);
}

}  // namespace remotewm::host::win
