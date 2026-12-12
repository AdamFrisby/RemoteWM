#include "win_backend.h"

#include <audiopolicy.h>
#include <bit>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#include "remotewm/base/log.h"
#include "tray.h"
#include "window_capture.h"

using namespace remotewm::seamless;

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif
#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif
#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

namespace remotewm::host::win {

namespace {

constexpr const char* kLog = "host.win";
WinBackend* gBackend = nullptr;  // the WinEvent hook trampoline target (one backend per process)

void CALLBACK winEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (gBackend) gBackend->onWinEvent(event, hwnd, idObject, idChild);
}

std::uint64_t nowMs() { return ::GetTickCount64(); }

std::wstring className(HWND h) {
    wchar_t buf[256];
    const int n = ::GetClassNameW(h, buf, 256);
    return std::wstring(buf, static_cast<std::size_t>(std::max(0, n)));
}

bool isCloaked(HWND h) {
    DWORD cloaked = 0;
    return SUCCEEDED(::DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked != 0;
}

// Shell surfaces that are not application windows.
bool shellWindow(const std::wstring& cls) {
    static const wchar_t* kShell[] = {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"NotifyIconOverflowWindow",
                                      L"TopLevelWindowForOverflowXamlIsland", L"Windows.UI.Core.CoreWindow", L"Shell_InputSwitchTopLevelWindow",
                                      L"XamlExplorerHostIslandWindow", L"ForegroundStaging", L"MultitaskingViewFrame", L"EdgeUiInputTopWndClass",
                                      L"ApplicationManager_ImmersiveShellWindow", L"Internet Explorer_Hidden", L"RemoteWMHostTrayWindow",
                                      L"Windows.Internal.Shell.TabProxyWindow", L"PseudoConsoleWindow", L"IME", L"MSCTFIME UI", L"RemoteWMHostIndicator"};
    for (const wchar_t* s : kShell)
        if (cls == s) return true;
    return false;
}

DWORD integrityOfProcess(HANDLE process) {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(process, TOKEN_QUERY, &token)) return 0xFFFFFFFF;
    DWORD rid = 0xFFFFFFFF;
    DWORD len = 0;
    ::GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &len);
    if (len > 0 && len < 4096) {
        std::vector<std::uint8_t> buf(len);
        if (::GetTokenInformation(token, TokenIntegrityLevel, buf.data(), len, &len)) {
            auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
            const UCHAR count = *::GetSidSubAuthorityCount(til->Label.Sid);
            if (count > 0) rid = *::GetSidSubAuthority(til->Label.Sid, static_cast<DWORD>(count - 1));
        }
    }
    ::CloseHandle(token);
    return rid;
}

struct Enum {
    std::vector<HWND> windows;  // top-most first
};
BOOL CALLBACK enumProc(HWND h, LPARAM lp) {
    auto* e = reinterpret_cast<Enum*>(lp);
    if (e->windows.size() < 4096) e->windows.push_back(h);
    return TRUE;
}

// keysym -> virtual key for the non-character keys. extended: the key needs KEYEVENTF_EXTENDEDKEY.
struct VkMap { std::uint32_t keysym; WORD vk; bool extended; };
constexpr VkMap kSpecial[] = {
    {0xff08, VK_BACK, false},     {0xff09, VK_TAB, false},       {0xff0d, VK_RETURN, false},   {0xff13, VK_PAUSE, false},
    {0xff14, VK_SCROLL, false},   {0xff1b, VK_ESCAPE, false},    {0xff50, VK_HOME, true},      {0xff51, VK_LEFT, true},
    {0xff52, VK_UP, true},        {0xff53, VK_RIGHT, true},      {0xff54, VK_DOWN, true},      {0xff55, VK_PRIOR, true},
    {0xff56, VK_NEXT, true},      {0xff57, VK_END, true},        {0xff61, VK_SNAPSHOT, true},  {0xff63, VK_INSERT, true},
    {0xff67, VK_APPS, true},      {0xff6a, VK_HELP, false},      {0xff7f, VK_NUMLOCK, true},   {0xff8d, VK_RETURN, true},
    {0xff95, VK_HOME, false},     {0xff96, VK_LEFT, false},      {0xff97, VK_UP, false},       {0xff98, VK_RIGHT, false},
    {0xff99, VK_DOWN, false},     {0xff9a, VK_PRIOR, false},     {0xff9b, VK_NEXT, false},     {0xff9c, VK_END, false},
    {0xff9e, VK_INSERT, false},   {0xff9f, VK_DELETE, false},    {0xffaa, VK_MULTIPLY, false}, {0xffab, VK_ADD, false},
    {0xffad, VK_SUBTRACT, false}, {0xffae, VK_DECIMAL, false},   {0xffaf, VK_DIVIDE, true},    {0xffe1, VK_LSHIFT, false},
    {0xffe2, VK_RSHIFT, false},   {0xffe3, VK_LCONTROL, false},  {0xffe4, VK_RCONTROL, true},  {0xffe5, VK_CAPITAL, false},
    {0xffe7, VK_LWIN, true},      {0xffe8, VK_RWIN, true},       {0xffe9, VK_LMENU, false},    {0xffea, VK_RMENU, true},
    {0xffeb, VK_LWIN, true},      {0xffec, VK_RWIN, true},       {0xfe03, VK_RMENU, true},     {0xffff, VK_DELETE, true},
};

std::optional<VkMap> specialKey(std::uint32_t keysym) {
    for (const auto& m : kSpecial)
        if (m.keysym == keysym) return m;
    if (keysym >= 0xffb0 && keysym <= 0xffb9) return VkMap{keysym, static_cast<WORD>(VK_NUMPAD0 + (keysym - 0xffb0)), false};
    if (keysym >= 0xffbe && keysym <= 0xffd5) return VkMap{keysym, static_cast<WORD>(VK_F1 + (keysym - 0xffbe)), false};
    return std::nullopt;
}

bool isModifierVk(WORD vk) {
    switch (vk) {
        case VK_LSHIFT: case VK_RSHIFT: case VK_LCONTROL: case VK_RCONTROL: case VK_LMENU: case VK_RMENU: case VK_LWIN: case VK_RWIN:
            return true;
        default: return false;
    }
}

// The Unicode code point a character keysym stands for (0 = not a character keysym).
std::uint32_t keysymToCodepoint(std::uint32_t ks) {
    if ((ks >= 0x20 && ks <= 0x7e) || (ks >= 0xa0 && ks <= 0xff)) return ks;
    if ((ks & 0xff000000u) == 0x01000000u) return ks & 0x00ffffffu;
    return 0;
}

template <class Visit>
bool visitPlayback(Visit visit) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<IMMDevice> output;
    ComPtr<IAudioSessionManager2> manager;
    ComPtr<IAudioSessionEnumerator> sessions;
    int count = 0;
    if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(devices.GetAddressOf()))) ||
        FAILED(devices->GetDefaultAudioEndpoint(eRender, eMultimedia, &output)) ||
        FAILED(output->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(manager.GetAddressOf()))) ||
        FAILED(manager->GetSessionEnumerator(&sessions)) || FAILED(sessions->GetCount(&count)))
        return false;
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> session;
        ComPtr<IAudioSessionControl2> owner;
        ComPtr<ISimpleAudioVolume> volume;
        DWORD audioPid = 0;
        if (FAILED(sessions->GetSession(i, &session)) || FAILED(session.As(&owner)) ||
            owner->GetProcessId(&audioPid) != S_OK || !audioPid || FAILED(session.As(&volume))) continue;
        visit(audioPid, volume.Get());
    }
    return true;
}

}  // namespace

WinBackend::WinBackend() {
    wakeEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    netEvent_ = ::WSACreateEvent();
    selfPid_ = ::GetCurrentProcessId();
    wchar_t setting[8]{};
    if (::GetEnvironmentVariableW(L"REMOTEWM_WINDOWS_CAPTURE", setting, 8) == 3 && !_wcsicmp(setting, L"wgc"))
        accelerated_ = makeWindowCapture();
    selfIntegrity_ = integrityOfProcess(::GetCurrentProcess());
}

WinBackend::~WinBackend() {
    for (auto h : hooks_) ::UnhookWinEvent(h);
    if (gBackend == this) gBackend = nullptr;
    tray_.reset();
    if (dib_) ::DeleteObject(dib_);
    if (memDc_) ::DeleteDC(memDc_);
    if (wakeEvent_) ::CloseHandle(wakeEvent_);
    if (netEvent_) ::WSACloseEvent(netEvent_);
}

bool WinBackend::init(std::string& error) {
    gBackend = this;
    const std::pair<DWORD, DWORD> ranges[] = {
        {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND},
        {EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND},
        {EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND},
        {EVENT_OBJECT_CREATE, EVENT_OBJECT_REORDER},           // create, destroy, show, hide, reorder
        {EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_NAMECHANGE},
        {EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED},
    };
    for (auto [lo, hi] : ranges) {
        HWINEVENTHOOK h = ::SetWinEventHook(lo, hi, nullptr, winEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        if (!h) {
            error = "SetWinEventHook failed (" + std::to_string(::GetLastError()) + ")";
            return false;
        }
        hooks_.push_back(h);
    }
    catalogue_.refresh();  // first scan in the background right away
    tray_ = std::make_unique<Tray>([this] { requestQuit(); }, [this] { return enrolHandler_ ? enrolHandler_() : std::string(); });
    if (!tray_->create()) log::warn(kLog, "tray.unavailable");  // no shell (e.g. no explorer): awareness by log only
    origin_ = POINT{::GetSystemMetrics(SM_XVIRTUALSCREEN), ::GetSystemMetrics(SM_YVIRTUALSCREEN)};
    return true;
}

void WinBackend::setDiscoveryPort(std::uint16_t port) {
    if (tray_) tray_->setDiscoveryPort(port);
}

std::string WinBackend::agentName() const { return "remotewm-host/0.1 (windows)"; }

BackendCapabilities WinBackend::capabilities() const {
    BackendCapabilities c;
    c.focus = c.raise = c.close = c.minimise = c.moveResize = c.nativeMaximise = true;
    c.fullscreen = false;
    c.appAudio = true;
    c.desktopChannel = true;
    c.processPlayback = true;
    c.webLinks = true;
    c.microphoneSink = true;
    c.capture = true;
    c.cursor = true;
    c.input = true;
    c.icons = c.apps = c.stats = true;
    return c;
}

void WinBackend::onWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild) {
    if (event == EVENT_SYSTEM_FOREGROUND) { changed_ = true; return; }
    if (!hwnd || idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;  // carets, cursors, child objects
    if (event == EVENT_OBJECT_DESTROY || ::GetAncestor(hwnd, GA_ROOT) == hwnd) changed_ = true;
}

void WinBackend::wait(std::span<const WaitSocket> sockets, int timeoutMs) {
    if (accelerated_) accelerated_->expire();
    for (const auto& s : sockets)
        ::WSAEventSelect(static_cast<SOCKET>(s.socket), netEvent_, FD_READ | FD_CLOSE | (s.write ? FD_WRITE : 0));
    // Window events arrive as messages (out-of-context WinEvent hooks) and are handled by the pump below.
    MSG msg;
    if (!::PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE)) {
        HANDLE handles[2] = {wakeEvent_, netEvent_};
        ::MsgWaitForMultipleObjectsEx(2, handles, static_cast<DWORD>(std::max(0, timeoutMs)), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    ::WSAResetEvent(netEvent_);
    for (int i = 0; i < 256 && ::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++i) {
        if (msg.message == WM_QUIT) { quit_ = true; break; }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    load_.update(cpuTimes(), static_cast<std::uint32_t>(::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)), nowMs());
}

void WinBackend::wake() { ::SetEvent(wakeEvent_); }

void WinBackend::pumpBriefly(int ms) {
    const std::uint64_t until = nowMs() + static_cast<std::uint64_t>(ms);
    MSG msg;
    while (nowMs() < until) {
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { quit_ = true; return; }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        ::MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}

WinBackend::ProcInfo& WinBackend::procInfo(DWORD pid) {
    auto it = procs_.find(pid);
    if (it != procs_.end()) {
        it->second.seenAt = nowMs();
        return it->second;
    }
    ProcInfo info;
    info.seenAt = nowMs();
    if (HANDLE p = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buf[MAX_PATH * 2];
        DWORD n = static_cast<DWORD>(std::size(buf));
        if (::QueryFullProcessImageNameW(p, 0, buf, &n)) info.exePath.assign(buf, n);
        // Match packaged windows by their process AppUserModelID, never by a caption or guessed filename.
        using GetAppId = LONG (WINAPI*)(HANDLE, UINT32*, PWSTR);
        static const auto queryAppId = std::bit_cast<GetAppId>(
            ::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"), "GetApplicationUserModelId"));
        UINT32 capacity = static_cast<UINT32>(std::size(buf));
        if (queryAppId && queryAppId(p, &capacity, buf) == ERROR_SUCCESS && capacity > 1)
            info.appUserModelId = buf;
        info.integrity = integrityOfProcess(p);
        ::CloseHandle(p);
    } else {
        info.integrity = 0xFFFFFFFF;  // cannot even query it: protected / elevated
    }
    std::wstring name = std::filesystem::path(info.exePath).stem().wstring();
    info.exeName = toUtf8(name);
    return procs_.emplace(pid, std::move(info)).first->second;
}

bool WinBackend::higherIntegrity(HWND h) {
    DWORD pid = 0;
    ::GetWindowThreadProcessId(h, &pid);
    if (pid == 0) return false;
    const DWORD il = procInfo(pid).integrity;
    return il == 0xFFFFFFFF || il > selfIntegrity_;
}

bool WinBackend::liveTopLevel(HWND h) const { return h && ::IsWindow(h) && ::GetAncestor(h, GA_ROOT) == h; }

Rect WinBackend::workArea() {
    RECT r{};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &r, 0);
    return Rect{r.left - origin_.x, r.top - origin_.y, r.right - r.left, r.bottom - r.top};
}

bool WinBackend::takeWindowsChanged() {
    return changed_.exchange(false) || nowMs() >= nextPlaybackPoll_;
}

DesktopSnapshot WinBackend::snapshot() {
    origin_ = POINT{::GetSystemMetrics(SM_XVIRTUALSCREEN), ::GetSystemMetrics(SM_YVIRTUALSCREEN)};
    DesktopSnapshot s;
    s.desktopWidth = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    s.desktopHeight = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    Enum e;
    ::EnumWindows(enumProc, reinterpret_cast<LPARAM>(&e));
    const HWND fg = ::GetForegroundWindow();
    const std::uint64_t now = nowMs();
    catalogue_.refresh();
    if (now >= nextPlaybackPoll_) {
        nextPlaybackPoll_ = now + 1000;
        playback_.clear();
        visitPlayback([&](DWORD pid, ISimpleAudioVolume* volume) {
            float gain = 0;
            BOOL muted = FALSE;
            if (FAILED(volume->GetMasterVolume(&gain)) || FAILED(volume->GetMute(&muted))) return;
            if (!(gain >= 0 && gain <= 1)) return;
            // A process may own multiple sessions. Show the highest level, and mute only if all are muted.
            auto& item = playback_[pid];
            item.level = std::max(item.level, static_cast<int>(gain * 100.f + .5f));
            item.muted = item.muted && muted;
        });
    }

    struct Cand { HWND h; bool managed; std::wstring cls; DWORD pid; };
    std::vector<Cand> cands;
    std::set<DWORD> managedPids;
    std::set<HWND> managedSet;
    for (HWND h : e.windows) {
        if (!::IsWindowVisible(h) || isCloaked(h)) continue;
        DWORD pid = 0;
        ::GetWindowThreadProcessId(h, &pid);
        if (pid == selfPid_) continue;
        std::wstring cls = className(h);
        if (shellWindow(cls)) continue;
        const LONG_PTR style = ::GetWindowLongPtrW(h, GWL_STYLE), ex = ::GetWindowLongPtrW(h, GWL_EXSTYLE);
        RECT wr{};
        ::GetWindowRect(h, &wr);
        const bool iconic = ::IsIconic(h);
        if (!iconic && (wr.right - wr.left <= 1 || wr.bottom - wr.top <= 1)) continue;
        const bool caption = (style & WS_CAPTION) == WS_CAPTION;
        const bool appWindow = (ex & WS_EX_APPWINDOW) != 0;
        const bool tool = (ex & WS_EX_TOOLWINDOW) != 0;
        const bool managed = appWindow || (caption && !(ex & WS_EX_NOACTIVATE)) || (iconic && !tool);
        if (!managed && iconic) continue;
        cands.push_back({h, managed, std::move(cls), pid});
        if (managed) { managedPids.insert(pid); managedSet.insert(h); }
    }
    int popups = 0;
    std::vector<RemoteWindow> topFirst;
    for (const Cand& c : cands) {
        const HWND h = c.h;
        const HWND owner = ::GetWindow(h, GW_OWNER);
        const HWND ownerRoot = owner ? ::GetAncestor(owner, GA_ROOTOWNER) : nullptr;
        if (!c.managed) {
            // Popups: menus, tooltips, combo lists, and caption-less popups of apps we list (bounded).
            const bool known = c.cls == L"#32768" || c.cls == L"tooltips_class32" || c.cls == L"ComboLBox" || c.cls == L"Xaml_WindowedPopupClass";
            if (popups >= 32 || !(known || managedPids.contains(c.pid) || (ownerRoot && managedSet.contains(ownerRoot)))) continue;
            ++popups;
        }
        RemoteWindow w;
        w.id = static_cast<RemoteWindowId>(reinterpret_cast<std::uintptr_t>(h));
        WinCache& wc = cache_[h];
        wc.seenAt = now;
        wchar_t title[512];
        const int tn = ::InternalGetWindowText(h, title, 512);
        w.title = toUtf8(std::wstring_view(title, static_cast<std::size_t>(std::max(0, tn))));
        DWORD pid = c.pid;
        // UWP apps: the frame belongs to ApplicationFrameHost; the app is the hosted CoreWindow's process.
        ProcInfo* pi = &procInfo(pid);
        if (_wcsicmp(std::filesystem::path(pi->exePath).filename().c_str(), L"ApplicationFrameHost.exe") == 0)
            if (HWND core = ::FindWindowExW(h, nullptr, L"Windows.UI.Core.CoreWindow", nullptr)) {
                DWORD inner = 0;
                ::GetWindowThreadProcessId(core, &inner);
                if (inner) { pid = inner; pi = &procInfo(inner); }
            }
        w.pid = pid;
        if (auto session = playback_.find(pid); session != playback_.end()) {
            w.volumePercent = session->second.level;
            w.audioMuted = session->second.muted;
        }
        w.appId = w.wmClass = pi->exeName;
        w.wmInstance = toUtf8(c.cls);
        const LONG_PTR style = ::GetWindowLongPtrW(h, GWL_STYLE), ex = ::GetWindowLongPtrW(h, GWL_EXSTYLE);
        w.state = WindowState{};
        w.state.mapped = true;
        w.state.minimised = ::IsIconic(h) != 0;
        w.state.maximised = ::IsZoomed(h) != 0;
        w.state.focused = c.managed && h == fg;
        w.state.overrideRedirect = !c.managed;
        if (c.managed && owner && !::IsWindowEnabled(owner)) w.state.modal = true;
        if (owner && ownerRoot && ownerRoot != h) {
            const auto ownerId = static_cast<RemoteWindowId>(reinterpret_cast<std::uintptr_t>(managedSet.contains(ownerRoot) ? ownerRoot : owner));
            w.parent = w.transientFor = ownerId;
        }
        if (!c.managed) {
            w.type = c.cls == L"#32768" || c.cls == L"Xaml_WindowedPopupClass" ? WindowType::PopupMenu
                     : c.cls == L"tooltips_class32" ? WindowType::Tooltip
                     : c.cls == L"ComboLBox" ? WindowType::Combo : WindowType::Unknown;
        } else {
            w.type = (ex & WS_EX_TOOLWINDOW) ? WindowType::Utility : (owner && w.parent) ? WindowType::Dialog : WindowType::Normal;
        }
        // Geometry: client area in desktop coordinates; frame = visible decoration around it.
        if (!w.state.minimised) {
            RECT cr{};
            ::GetClientRect(h, &cr);
            POINT tl{0, 0};
            ::ClientToScreen(h, &tl);
            w.rect = Rect{tl.x - origin_.x, tl.y - origin_.y, cr.right - cr.left, cr.bottom - cr.top};
            RECT fr{};
            if (FAILED(::DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &fr, sizeof fr))) ::GetWindowRect(h, &fr);
            auto clampExt = [](LONG v) { return static_cast<std::int32_t>(std::clamp<LONG>(v, 0, 1024)); };
            w.frame = FrameExtents{clampExt(tl.x - fr.left), clampExt(fr.right - (tl.x + cr.right)), clampExt(tl.y - fr.top),
                                   clampExt(fr.bottom - (tl.y + cr.bottom))};
            if (c.managed) { wc.lastRect = w.rect; wc.lastFrame = w.frame; }
        } else if (!wc.lastRect.empty()) {
            w.rect = wc.lastRect;
            w.frame = wc.lastFrame;
        } else {
            WINDOWPLACEMENT wp{};
            wp.length = sizeof wp;
            ::GetWindowPlacement(h, &wp);
            const Rect area = workArea();  // placement is in workspace coordinates
            w.rect = Rect{wp.rcNormalPosition.left + area.x + 8, wp.rcNormalPosition.top + area.y + 31,
                          std::max<LONG>(1, wp.rcNormalPosition.right - wp.rcNormalPosition.left - 16),
                          std::max<LONG>(1, wp.rcNormalPosition.bottom - wp.rcNormalPosition.top - 39)};
            w.frame = FrameExtents{8, 8, 31, 8};
        }
        if (c.managed) {
            // Size hints: fixed for windows without a sizing border, else WM_GETMINMAXINFO (asked once, bounded).
            if (!(style & WS_THICKFRAME)) {
                if (!w.state.minimised) w.hints.min = w.hints.max = Size{w.rect.w, w.rect.h};
            } else {
                if (!wc.hintsKnown && !w.state.minimised) {
                    MINMAXINFO mmi{};
                    DWORD_PTR res = 0;
                    if (::SendMessageTimeoutW(h, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&mmi), SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, 50, &res)) {
                        RECT wr{};
                        ::GetWindowRect(h, &wr);
                        const int dw = (wr.right - wr.left) - w.rect.w, dh = (wr.bottom - wr.top) - w.rect.h;
                        const int minW = std::max<LONG>(mmi.ptMinTrackSize.x, ::GetSystemMetrics(SM_CXMINTRACK)) - dw;
                        const int minH = std::max<LONG>(mmi.ptMinTrackSize.y, ::GetSystemMetrics(SM_CYMINTRACK)) - dh;
                        wc.hints.min = Size{std::max(1, minW), std::max(1, minH)};
                    }
                    wc.hintsKnown = true;
                }
                w.hints = wc.hints;
            }
            // Icon serial: the icon handle the window currently uses (re-read every 5 s; bounded messages).
            if (wc.iconAt == 0 || now >= wc.iconAt + 5000) {
                wc.iconAt = now;
                DWORD_PTR hi = 0;
                if (!::SendMessageTimeoutW(h, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, 20, &hi) || !hi)
                    if (!::SendMessageTimeoutW(h, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, 20, &hi)) hi = 0;
                if (!hi) hi = static_cast<DWORD_PTR>(::GetClassLongPtrW(h, GCLP_HICON));
                if (!hi) hi = static_cast<DWORD_PTR>(::GetClassLongPtrW(h, GCLP_HICONSM));
                wc.icon = reinterpret_cast<HICON>(hi);
                // No window icon: the executable's icon (fetched on demand) still exists.
                const std::string key = std::to_string(hi) + "|" + toUtf8(pi->exePath);
                wc.iconSerial = hi || !pi->exePath.empty() ? fnv1a(key) : 0;
            }
            w.iconSerial = wc.iconSerial;
            w.desktopFile = catalogue_.idForExecutable(pi->appUserModelId);
            if (w.desktopFile.empty()) w.desktopFile = catalogue_.idForExecutable(pi->exePath);
        }
        topFirst.push_back(std::move(w));
    }
    // Forget caches of windows / processes that are gone.
    std::erase_if(cache_, [&](const auto& kv) { return kv.second.seenAt + 60000 < now && !::IsWindow(kv.first); });
    std::erase_if(procs_, [&](const auto& kv) { return kv.second.seenAt + 60000 < now; });
    s.windows.assign(topFirst.rbegin(), topFirst.rend());  // bottom-to-top
    for (auto& w : s.windows) {
        w.rect.w = std::clamp(w.rect.w, 0, 32767);
        w.rect.h = std::clamp(w.rect.h, 0, 32767);
    }
    return s;
}

// ---- window requests ---------------------------------------------------------------------------------------

bool WinBackend::foreground(HWND h) {
    auto isFg = [&] { return ::GetForegroundWindow() == h; };
    if (isFg()) return true;
    if (::IsIconic(h)) ::ShowWindowAsync(h, SW_RESTORE);
    // 1. We just produced input (an empty mouse event), so the foreground lock lets us hand the focus on.
    INPUT none{};
    none.type = INPUT_MOUSE;
    ::SendInput(1, &none, sizeof none);
    ::SetForegroundWindow(h);
    for (int i = 0; i < 10 && !isFg(); ++i) pumpBriefly(10);
    if (isFg()) return true;
    // 2. Share the foreground thread's input state for a moment.
    const DWORD me = ::GetCurrentThreadId();
    const DWORD fgThread = ::GetWindowThreadProcessId(::GetForegroundWindow(), nullptr);
    if (fgThread && fgThread != me && ::AttachThreadInput(me, fgThread, TRUE)) {
        ::BringWindowToTop(h);
        ::SetForegroundWindow(h);
        ::AttachThreadInput(me, fgThread, FALSE);
        for (int i = 0; i < 10 && !isFg(); ++i) pumpBriefly(10);
        if (isFg()) return true;
    }
    // 3. Last resort: a synthetic Alt tap (may flash a menu bar's mnemonics in some apps).
    sendKey(VK_MENU, true, false);
    sendKey(VK_MENU, false, false);
    ::SetForegroundWindow(h);
    for (int i = 0; i < 20 && !isFg(); ++i) pumpBriefly(10);
    return isFg();
}

std::string WinBackend::focus(const RemoteWindow& w) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    return foreground(h) ? "" : "focus_failed";
}

std::string WinBackend::raise(const RemoteWindow& w) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    ::SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    return {};
}

// Change only render sessions owned by this live window's process. The controller never supplies a PID.
std::string WinBackend::muteApp(const RemoteWindow& w, bool mute) {
    return controlPlayback(w, -1, mute);
}

std::string WinBackend::setAppVolume(const RemoteWindow& w, int percent) {
    if (percent < 0 || percent > 100) return "invalid_volume";
    return controlPlayback(w, percent, false);
}

std::string WinBackend::controlPlayback(const RemoteWindow& w, int level, bool mute) {
    const HWND h = hwndOf(w);
    DWORD pid = 0;
    if (!liveTopLevel(h) || !::GetWindowThreadProcessId(h, &pid) || !pid || pid == selfPid_) return "not_found";
    if (pid != w.pid) {
        const HWND child = ::FindWindowExW(h, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
        if (!child || !::GetWindowThreadProcessId(child, &pid) || !pid || pid != w.pid) return "not_found";
    }
    bool found = false;
    const bool available = visitPlayback([&](DWORD owner, ISimpleAudioVolume* volume) {
        if (owner != pid) return;
        const HRESULT result = level < 0 ? volume->SetMute(mute ? TRUE : FALSE, nullptr)
                                         : volume->SetMasterVolume(static_cast<float>(level) / 100.f, nullptr);
        if (SUCCEEDED(result)) found = true;
    });
    if (!available) return "audio_unavailable";
    nextPlaybackPoll_ = 0;
    return found ? "" : "no_app_audio_session";
}

std::string WinBackend::close(const RemoteWindow& w) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    if (higherIntegrity(h)) return "elevated_window";
    // Polite: the same as the title bar's close button. Never terminates the process.
    return ::PostMessageW(h, WM_SYSCOMMAND, SC_CLOSE, 0) ? "" : "unsupported";
}

std::string WinBackend::minimise(const RemoteWindow& w) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    if (higherIntegrity(h)) return "elevated_window";
    ::ShowWindowAsync(h, SW_MINIMIZE);
    return {};
}

std::string WinBackend::maximise(const RemoteWindow& w) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    if (higherIntegrity(h)) return "elevated_window";
    const LONG_PTR style = ::GetWindowLongPtrW(h, GWL_STYLE);
    if (!(style & WS_MAXIMIZEBOX) && !(style & WS_THICKFRAME)) return "unsupported";
    ::ShowWindowAsync(h, SW_MAXIMIZE);
    return {};
}

std::string WinBackend::restore(const RemoteWindow& w) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    if (higherIntegrity(h)) return "elevated_window";
    if (::IsZoomed(h) || ::IsIconic(h)) ::ShowWindowAsync(h, SW_RESTORE);
    return {};
}

std::string WinBackend::setFullscreen(const RemoteWindow&, bool) { return "unsupported"; }

std::string WinBackend::setClientRect(const RemoteWindow& w, Size size, std::optional<Point> position) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    if (higherIntegrity(h)) return "elevated_window";
    if (::IsZoomed(h) || ::IsIconic(h)) {
        ::ShowWindowAsync(h, SW_RESTORE);
        for (int i = 0; i < 30 && (::IsZoomed(h) || ::IsIconic(h)); ++i) pumpBriefly(10);
    }
    RECT wr{}, cr{};
    ::GetWindowRect(h, &wr);
    ::GetClientRect(h, &cr);
    POINT tl{0, 0};
    ::ClientToScreen(h, &tl);
    const LONG dl = tl.x - wr.left, dt = tl.y - wr.top;
    const LONG dr = wr.right - (tl.x + cr.right), db = wr.bottom - (tl.y + cr.bottom);
    const POINT target = position ? toScreen(*position) : tl;
    ::SetWindowPos(h, nullptr, target.x - dl, target.y - dt, size.w + dl + dr, size.h + dt + db,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    return {};
}

// ---- icons, apps, stats ------------------------------------------------------------------------------------

std::optional<WindowIcon> WinBackend::windowIcon(const RemoteWindow& w) {
    const HWND h = hwndOf(w);
    auto it = cache_.find(h);
    std::optional<Image> img;
    if (it != cache_.end() && it->second.icon) img = iconToImage(it->second.icon);
    if (!img || allTransparent(*img)) {  // the executable's icon
        DWORD pid = w.pid;
        if (!pid) ::GetWindowThreadProcessId(h, &pid);
        const auto& pi = procInfo(pid);
        if (!pi.exePath.empty()) {
            HICON large = nullptr;
            if (::ExtractIconExW(pi.exePath.c_str(), 0, &large, nullptr, 1) > 0 && large) {
                img = iconToImage(large);
                ::DestroyIcon(large);
            }
        }
    }
    if (!img || img->empty()) return std::nullopt;
    const Image fitted = fitWithin(*img, 48);
    WindowIcon icon;
    icon.serial = w.iconSerial;
    icon.width = fitted.width;
    icon.height = fitted.height;
    icon.argb = fitted.bgra;
    return icon;
}

std::vector<AppEntry> WinBackend::appCatalogue() {
    return catalogue_.entries(15000);  // only the very first list_apps after start-up can wait for the scan
}

std::string WinBackend::launch(std::string_view appId) {
    const std::string err = catalogue_.launch(appId);
    if (err.empty()) changed_ = true;
    return err;
}

CpuTimes WinBackend::cpuTimes() {
    FILETIME idle{}, kernel{}, user{};
    if (!::GetSystemTimes(&idle, &kernel, &user)) return {};
    auto u = [](FILETIME f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    const std::uint64_t total = u(kernel) + u(user);  // kernel time includes idle time
    const std::uint64_t idleT = u(idle);
    return CpuTimes{total >= idleT ? total - idleT : 0, total, true};
}

HostStats WinBackend::hostStats() {
    HostStats s;
    s.cpus = static_cast<std::uint32_t>(::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (::GlobalMemoryStatusEx(&m)) {
        s.memTotal = m.ullTotalPhys;
        s.memAvailable = m.ullAvailPhys;
        // The commit limit is physical memory + page files: the page-file part is the "swap".
        s.swapTotal = m.ullTotalPageFile > m.ullTotalPhys ? m.ullTotalPageFile - m.ullTotalPhys : 0;
        const std::uint64_t availPage = m.ullAvailPageFile > m.ullAvailPhys ? m.ullAvailPageFile - m.ullAvailPhys : 0;
        s.swapFree = std::min(availPage, s.swapTotal);
    }
    s.uptimeSeconds = ::GetTickCount64() / 1000;
    s.hostname = computerName();
    s.load1 = load_.load1();
    s.load5 = load_.load5();
    s.load15 = load_.load15();
    return s;
}

// ---- capture --------------------------------------------------------------------------------------------

void WinBackend::stopWindowCapture() {
    if (accelerated_) accelerated_->stop();
}

std::optional<CapturedWindow> WinBackend::captureWindow(const RemoteWindow& w) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h) || ::IsIconic(h) || !::IsWindowVisible(h)) return std::nullopt;
    RECT wr{}, cr{};
    ::GetWindowRect(h, &wr);
    ::GetClientRect(h, &cr);
    POINT tl{0, 0};
    ::ClientToScreen(h, &tl);
    const int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    if (ww <= 0 || wh <= 0 || cw <= 0 || ch <= 0 || ww > 8192 || wh > 8192) return std::nullopt;
    if (accelerated_ && w.state.focused && !w.state.overrideRedirect && h == ::GetForegroundWindow()) {
        if (auto frame = accelerated_->read(h, wr, tl, cw, ch)) return frame;
    }
    if (!memDc_) memDc_ = ::CreateCompatibleDC(nullptr);
    if (ww > dibW_ || wh > dibH_) {
        if (dib_) ::DeleteObject(dib_);
        dibW_ = std::max(ww, dibW_);
        dibH_ = std::max(wh, dibH_);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = dibW_;
        bi.bmiHeader.biHeight = -dibH_;  // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        dib_ = ::CreateDIBSection(memDc_, &bi, DIB_RGB_COLORS, &dibBits_, nullptr, 0);
        if (!dib_) { dibW_ = dibH_ = 0; return std::nullopt; }
        ::SelectObject(memDc_, dib_);
    }
    const bool layeredPopup = w.state.overrideRedirect && (::GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_LAYERED);
    if (layeredPopup) {
        // Layered windows can leave their transparent border untouched in a reused DIB.
        ::GdiFlush();
        for (int row = 0; row < wh; ++row)
            std::memset(static_cast<std::uint8_t*>(dibBits_) + static_cast<std::size_t>(row) * dibW_ * 4, 0,
                        static_cast<std::size_t>(ww) * 4);
    }
    if (!::PrintWindow(h, memDc_, PW_RENDERFULLCONTENT)) return std::nullopt;
    ::GdiFlush();
    const int ox = tl.x - wr.left, oy = tl.y - wr.top;
    if (ox < 0 || oy < 0 || ox + cw > ww || oy + ch > wh) return std::nullopt;
    CapturedWindow out;
    out.width = cw;
    out.height = ch;
    out.bgra.resize(static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch) * 4);
    const auto* base = static_cast<const std::uint8_t*>(dibBits_);
    const std::size_t stride = static_cast<std::size_t>(dibW_) * 4;
    for (int y = 0; y < ch; ++y)
        std::memcpy(out.bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(cw) * 4,
                    base + static_cast<std::size_t>(oy + y) * stride + static_cast<std::size_t>(ox) * 4, static_cast<std::size_t>(cw) * 4);
    if (layeredPopup) {
        bool visible = false;
        bool premultiplied = true;
        for (std::size_t i = 0; i < out.bgra.size(); i += 4) {
            const auto a = out.bgra[i + 3];
            visible |= a != 0;
            if (std::max({out.bgra[i], out.bgra[i + 1], out.bgra[i + 2]}) > a) {
                premultiplied = false;
                break;
            }
        }
        out.premultipliedAlpha = visible && premultiplied;
    }
    return out;
}

std::optional<CursorImage> WinBackend::cursorImage(std::uint32_t knownSerial) {
    CURSORINFO ci{};
    ci.cbSize = sizeof ci;
    if (!::GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return std::nullopt;
    const std::uint32_t serial = fnv1a(std::to_string(reinterpret_cast<std::uintptr_t>(ci.hCursor)));
    if (serial == knownSerial) return std::nullopt;
    ICONINFO ii{};
    if (!::GetIconInfo(ci.hCursor, &ii)) return std::nullopt;
    const POINT hot{static_cast<LONG>(ii.xHotspot), static_cast<LONG>(ii.yHotspot)};
    if (ii.hbmColor) ::DeleteObject(ii.hbmColor);
    if (ii.hbmMask) ::DeleteObject(ii.hbmMask);
    auto img = iconToImage(ci.hCursor);
    if (!img || img->width > 256 || img->height > 256) return std::nullopt;
    CursorImage c;
    c.serial = serial;
    c.width = static_cast<std::uint32_t>(img->width);
    c.height = static_cast<std::uint32_t>(img->height);
    c.hotX = std::min<std::uint32_t>(static_cast<std::uint32_t>(std::max<LONG>(0, hot.x)), c.width - 1);
    c.hotY = std::min<std::uint32_t>(static_cast<std::uint32_t>(std::max<LONG>(0, hot.y)), c.height - 1);
    c.bgra.resize(img->bgra.size());
    for (std::size_t i = 0; i + 3 < img->bgra.size(); i += 4) {  // premultiply
        const unsigned a = img->bgra[i + 3];
        c.bgra[i] = static_cast<std::byte>(img->bgra[i] * a / 255);
        c.bgra[i + 1] = static_cast<std::byte>(img->bgra[i + 1] * a / 255);
        c.bgra[i + 2] = static_cast<std::byte>(img->bgra[i + 2] * a / 255);
        c.bgra[i + 3] = static_cast<std::byte>(a);
    }
    return c;
}

// ---- input ------------------------------------------------------------------------------------------------

namespace {
std::int64_t monotonicUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace

void WinBackend::pace(bool modifier, bool down) {
    if (pacer_.modifierAfterKeys(modifier)) {
        // The window's thread first takes the keys in front of it (bounded: a hung target costs at most 100 ms).
        const HWND fg = ::GetForegroundWindow();
        DWORD_PTR result = 0;
        if (fg) ::SendMessageTimeoutW(fg, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 100, &result);
    }
    if (const std::int64_t wait = pacer_.delayUs(modifier, down, monotonicUs()); wait > 0)
        std::this_thread::sleep_for(std::chrono::microseconds(wait));
    pacer_.injected(modifier, down, monotonicUs());
}

void WinBackend::sendKey(WORD vk, bool down, bool extended) {
    pace(isModifierVk(vk) || vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU, down);  // key_plan.h
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX) & 0xff);
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
    ::SendInput(1, &in, sizeof in);
}

void WinBackend::sendMouse(DWORD flags, LONG x, LONG y, DWORD data) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = x;
    in.mi.dy = y;
    in.mi.mouseData = data;
    in.mi.dwFlags = flags;
    ::SendInput(1, &in, sizeof in);
}

void WinBackend::moveTo(POINT p) {
    const int vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN), vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = std::max(2, ::GetSystemMetrics(SM_CXVIRTUALSCREEN)), vh = std::max(2, ::GetSystemMetrics(SM_CYVIRTUALSCREEN));
    const LONG nx = static_cast<LONG>((static_cast<std::int64_t>(p.x - vx) * 65535 + (vw - 1) / 2) / (vw - 1));
    const LONG ny = static_cast<LONG>((static_cast<std::int64_t>(p.y - vy) * 65535 + (vh - 1) / 2) / (vh - 1));
    sendMouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, nx, ny, 0);
}

std::string WinBackend::pointer(const RemoteWindow& w, const PointerInput& in) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    if (higherIntegrity(h)) return "elevated_window";
    RECT cr{};
    ::GetClientRect(h, &cr);
    POINT pt{std::clamp<LONG>(in.x, 0, std::max<LONG>(0, cr.right - 1)), std::clamp<LONG>(in.y, 0, std::max<LONG>(0, cr.bottom - 1))};
    ::ClientToScreen(h, &pt);
    using A = PointerInput::Action;
    if (in.action == A::ButtonDown && !w.state.overrideRedirect) {
        foreground(h);  // a click activates the window anyway; this also brings it above what covers it
        ::BringWindowToTop(h);
    }
    if (in.action == A::ButtonDown) {
        // The click goes wherever the pointer is: refuse instead of clicking into another program's window.
        const HWND at = ::WindowFromPoint(pt);
        const HWND root = at ? ::GetAncestor(at, GA_ROOT) : nullptr;
        DWORD atPid = 0, targetPid = 0;
        if (root) ::GetWindowThreadProcessId(root, &atPid);
        ::GetWindowThreadProcessId(h, &targetPid);
        if (root != h && atPid != targetPid) return "occluded";
    }
    moveTo(pt);
    if (in.action == A::Move) return {};
    if (in.action == A::Wheel) {
        if (in.wheelY) sendMouse(MOUSEEVENTF_WHEEL, 0, 0, static_cast<DWORD>(-in.wheelY * WHEEL_DELTA));
        if (in.wheelX) sendMouse(MOUSEEVENTF_HWHEEL, 0, 0, static_cast<DWORD>(in.wheelX * WHEEL_DELTA));
        return {};
    }
    const bool down = in.action == A::ButtonDown;
    std::uint8_t button = in.button;
    if (::GetSystemMetrics(SM_SWAPBUTTON) && (button == 1 || button == 3)) button = button == 1 ? 3 : 1;  // protocol 1 = primary
    DWORD flags = 0, data = 0;
    switch (button) {
        case 1: flags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
        case 2: flags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
        case 3: flags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
        case 8: flags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; data = XBUTTON1; break;
        case 9: flags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; data = XBUTTON2; break;
        default: return "bad_request";
    }
    sendMouse(flags, 0, 0, data);
    if (down) buttons_ |= 1u << in.button;
    else buttons_ &= ~(1u << in.button);
    return {};
}

HKL WinBackend::targetLayout() const {
    const HWND fg = ::GetForegroundWindow();
    return ::GetKeyboardLayout(fg ? ::GetWindowThreadProcessId(fg, nullptr) : 0);
}

std::string WinBackend::key(const RemoteWindow& w, const KeyInput& in) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h)) return "not_found";
    if (higherIntegrity(h)) return "elevated_window";
    if (!in.down) {
        // Release what the matching press holds (by physical code first, then by keysym). Tapped keys hold nothing.
        auto it = std::find_if(held_.begin(), held_.end(), [&](const Held& k) { return in.code ? k.code == in.code : k.keysym == in.keysym; });
        if (it == held_.end() && in.code) it = std::find_if(held_.begin(), held_.end(), [&](const Held& k) { return k.keysym == in.keysym; });
        if (it != held_.end()) {
            sendKey(it->vk, false, it->extended);
            held_.erase(it);
        }
        return {};
    }
    // Keys go to the foreground window: make sure that is the target (for a popup: its owner).
    HWND want = h;
    if (w.state.overrideRedirect) {
        const HWND owner = ::GetWindow(h, GW_OWNER);
        want = owner ? ::GetAncestor(owner, GA_ROOTOWNER) : ::GetForegroundWindow();
    }
    if (::GetForegroundWindow() != want && !foreground(want)) return "focus_failed";
    return keyDown(h, in);
}

std::string WinBackend::keyDown(HWND, const KeyInput& in) {
    auto heldVk = [&](WORD vk) { return std::any_of(held_.begin(), held_.end(), [&](const Held& k) { return k.vk == vk; }); };
    const bool shiftHeld = heldVk(VK_LSHIFT) || heldVk(VK_RSHIFT);
    const bool ctrlHeld = heldVk(VK_LCONTROL) || heldVk(VK_RCONTROL);
    const bool altHeld = heldVk(VK_LMENU) || heldVk(VK_RMENU);
    const bool superHeld = heldVk(VK_LWIN) || heldVk(VK_RWIN);
    // Modifiers the controller reports as held but that are not down here are held around this key.
    std::vector<std::pair<WORD, bool>> around;  // vk, extended
    if ((in.modifiers & kModControl) && !ctrlHeld) around.push_back({VK_LCONTROL, false});
    if ((in.modifiers & kModAlt) && !altHeld) around.push_back({VK_LMENU, false});
    if ((in.modifiers & kModSuper) && !superHeld) around.push_back({VK_LWIN, true});

    if (auto sk = specialKey(in.keysym)) {
        if (isModifierVk(sk->vk) || sk->vk == VK_CAPITAL || sk->vk == VK_NUMLOCK || around.empty()) {
            if ((in.modifiers & kModShift) && !shiftHeld && !isModifierVk(sk->vk)) around.push_back({VK_LSHIFT, false});
        } else if ((in.modifiers & kModShift) && !shiftHeld) {
            around.push_back({VK_LSHIFT, false});
        }
        if (around.empty()) {  // plain press: held until its release
            sendKey(sk->vk, true, sk->extended);
            held_.push_back(Held{in.code, in.keysym, sk->vk, sk->extended});
            return {};
        }
        for (auto [vk, ext] : around) sendKey(vk, true, ext);
        sendKey(sk->vk, true, sk->extended);
        sendKey(sk->vk, false, sk->extended);
        for (auto it = around.rbegin(); it != around.rend(); ++it) sendKey(it->first, false, it->second);
        return {};
    }
    const std::uint32_t cp = keysymToCodepoint(in.keysym);
    if (cp == 0 || cp > 0x10FFFF) return "unsupported_key";
    // A key of the current layout that produces this character (with Shift / AltGr as it requires), or the
    // character itself when the layout has none.
    const SHORT scan = cp <= 0xFFFF ? ::VkKeyScanExW(static_cast<WCHAR>(cp), targetLayout()) : SHORT(-1);
    const bool capsLock = (::GetKeyState(VK_CAPITAL) & 1) != 0;
    const bool alpha = cp <= 0xFFFF && ::IsCharAlphaW(static_cast<WCHAR>(cp));
    const bool shortcut = (in.modifiers & (kModControl | kModAlt | kModSuper)) != 0;
    const CharKeyPlan plan = planCharKey(scan, capsLock, alpha, shiftHeld, shortcut);
    if (plan.kind == CharKeyPlan::Kind::Unsupported) return "unsupported_key";  // a shortcut the layout cannot type
    if (plan.kind == CharKeyPlan::Kind::Unicode) {
        // Type the character itself (UTF-16 units), independent of the layout. A tap: nothing is held.
        wchar_t units[2];
        int n = 1;
        if (cp >= 0x10000) {
            units[0] = static_cast<wchar_t>(0xD800 + ((cp - 0x10000) >> 10));
            units[1] = static_cast<wchar_t>(0xDC00 + ((cp - 0x10000) & 0x3FF));
            n = 2;
        } else {
            units[0] = static_cast<wchar_t>(cp);
        }
        for (int i = 0; i < n; ++i) {
            INPUT ev[2] = {};
            for (int k = 0; k < 2; ++k) {
                ev[k].type = INPUT_KEYBOARD;
                ev[k].ki.wScan = static_cast<WORD>(units[i]);
                ev[k].ki.dwFlags = KEYEVENTF_UNICODE | (k ? KEYEVENTF_KEYUP : 0);
            }
            pace(false, true);
            ::SendInput(2, ev, sizeof(INPUT));
        }
        return {};
    }
    const WORD vk = plan.vk;
    std::vector<WORD> releasedShift;
    if (plan.shift) around.push_back({VK_LSHIFT, false});
    if (plan.releaseHeldShift)
        for (const auto& k : held_)
            if (k.vk == VK_LSHIFT || k.vk == VK_RSHIFT) releasedShift.push_back(k.vk);
    if (plan.altGr) {
        if (!ctrlHeld) around.push_back({VK_LCONTROL, false});
        if (!altHeld) around.push_back({VK_RMENU, true});
    }
    if (around.empty() && releasedShift.empty()) {
        sendKey(vk, true, false);
        held_.push_back(Held{in.code, in.keysym, vk, false});
        return {};
    }
    // Synthesised modifiers: tap the key so that nothing (auto-repeat, a later release) sees them wrong.
    for (WORD s : releasedShift) sendKey(s, false, false);
    for (auto [m, ext] : around) sendKey(m, true, ext);
    sendKey(vk, true, false);
    sendKey(vk, false, false);
    for (auto it = around.rbegin(); it != around.rend(); ++it) sendKey(it->first, false, it->second);
    for (WORD s : releasedShift) sendKey(s, true, false);
    return {};
}

void WinBackend::releaseKeys() {
    // Ordinary keys first, modifiers last.
    std::stable_partition(held_.begin(), held_.end(), [](const Held& k) { return !isModifierVk(k.vk); });
    for (const auto& k : held_) sendKey(k.vk, false, k.extended);
    held_.clear();
}

void WinBackend::releaseButtons() {
    for (int b : {1, 2, 3, 8, 9}) {
        if (!(buttons_ & (1u << b))) continue;
        int phys = b;
        if (::GetSystemMetrics(SM_SWAPBUTTON) && (phys == 1 || phys == 3)) phys = phys == 1 ? 3 : 1;
        const DWORD flags = phys == 1 ? MOUSEEVENTF_LEFTUP : phys == 2 ? MOUSEEVENTF_MIDDLEUP : phys == 3 ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_XUP;
        sendMouse(flags, 0, 0, phys == 8 ? XBUTTON1 : phys == 9 ? XBUTTON2 : 0);
    }
    buttons_ = 0;
}

void WinBackend::controllersChanged(const std::vector<std::string>& names) {
    if (tray_) tray_->setControllers(names);
    std::string joined;
    for (const auto& n : names) joined += (joined.empty() ? "" : ", ") + n;
    log::info(kLog, "controllers.changed", {{"count", names.size()}, {"names", joined}});
}

}  // namespace remotewm::host::win
