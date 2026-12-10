// Desktop-level input for the native stream on Windows: the controller's keys / pointer go to whatever has focus
// on the console desktop, as on a local keyboard (unlike the per-window seamless path in win_backend.cpp, which
// targets one window). Keys arrive as X keysyms with separate modifier events (the controller forwards Shift etc.).
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <optional>
#include <vector>

#include "stream_win.h"

namespace remotewm::host::win {
namespace {

struct VkKey { std::uint32_t keysym; WORD vk; bool extended; };
// Non-character keysyms (X11 keysymdef.h) -> virtual key; extended = KEYEVENTF_EXTENDEDKEY.
constexpr VkKey kKeys[] = {
    {0xff08, VK_BACK, false},     {0xff09, VK_TAB, false},      {0xff0d, VK_RETURN, false},    {0xff13, VK_PAUSE, false},
    {0xff14, VK_SCROLL, false},   {0xff1b, VK_ESCAPE, false},   {0xff50, VK_HOME, true},       {0xff51, VK_LEFT, true},
    {0xff52, VK_UP, true},        {0xff53, VK_RIGHT, true},     {0xff54, VK_DOWN, true},       {0xff55, VK_PRIOR, true},
    {0xff56, VK_NEXT, true},      {0xff57, VK_END, true},       {0xff61, VK_SNAPSHOT, true},   {0xff63, VK_INSERT, true},
    {0xff67, VK_APPS, true},      {0xff7f, VK_NUMLOCK, true},   {0xff8d, VK_RETURN, true},     {0xff95, VK_HOME, false},
    {0xff96, VK_LEFT, false},     {0xff97, VK_UP, false},       {0xff98, VK_RIGHT, false},     {0xff99, VK_DOWN, false},
    {0xff9a, VK_PRIOR, false},    {0xff9b, VK_NEXT, false},     {0xff9c, VK_END, false},       {0xff9e, VK_INSERT, false},
    {0xff9f, VK_DELETE, false},   {0xffaa, VK_MULTIPLY, false}, {0xffab, VK_ADD, false},       {0xffad, VK_SUBTRACT, false},
    {0xffae, VK_DECIMAL, false},  {0xffaf, VK_DIVIDE, true},    {0xffe1, VK_LSHIFT, false},    {0xffe2, VK_RSHIFT, false},
    {0xffe3, VK_LCONTROL, false}, {0xffe4, VK_RCONTROL, true},  {0xffe5, VK_CAPITAL, false},   {0xffe7, VK_LWIN, true},
    {0xffe8, VK_RWIN, true},      {0xffe9, VK_LMENU, false},    {0xffea, VK_RMENU, true},      {0xffeb, VK_LWIN, true},
    {0xffec, VK_RWIN, true},      {0xfe03, VK_RMENU, true},     {0xffff, VK_DELETE, true},     {0xff20, VK_RMENU, true},
};

std::optional<VkKey> namedKey(std::uint32_t ks) {
    for (const auto& k : kKeys)
        if (k.keysym == ks) return k;
    if (ks >= 0xffb0 && ks <= 0xffb9) return VkKey{ks, static_cast<WORD>(VK_NUMPAD0 + (ks - 0xffb0)), false};
    if (ks >= 0xffbe && ks <= 0xffd5) return VkKey{ks, static_cast<WORD>(VK_F1 + (ks - 0xffbe)), false};
    return std::nullopt;
}

std::uint32_t codepointOf(std::uint32_t ks) {
    if ((ks >= 0x20 && ks <= 0x7e) || (ks >= 0xa0 && ks <= 0xff)) return ks;
    if ((ks & 0xff000000u) == 0x01000000u) return ks & 0x00ffffffu;
    return 0;
}

INPUT keyInput(WORD vk, bool down, bool extended) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX) & 0xff);
    in.ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0) | (down ? 0 : KEYEVENTF_KEYUP);
    return in;
}
INPUT unicodeInput(WCHAR unit, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = unit;
    in.ki.dwFlags = KEYEVENTF_UNICODE | (down ? 0 : KEYEVENTF_KEYUP);
    return in;
}

}  // namespace

struct DesktopInjector::Impl {
    int originX = 0, originY = 0;
    InjectorOptions opts;
    std::uint64_t dropped = 0, sas = 0;

    // ADR 0014: Ctrl+Alt+Del cannot be injected (Windows takes a SAS only from SendSAS); Ctrl+Alt+End is RDP's way
    // of asking for it from a client whose own OS keeps Ctrl+Alt+Del. Both become a request to the service.
    bool held2(std::uint32_t a, std::uint32_t b) const { return held.count(a) || held.count(b); }
    bool ctrlAltHeld() const {
        const bool ctrl = held2(0x80000000u | 0x1D, 0x80000000u | 0x11D) || held2(0xffe3, 0xffe4);
        const bool alt = held2(0x80000000u | 0x38, 0x80000000u | 0x138) || held2(0xffe9, 0xffea);
        return ctrl && alt;
    }
    static bool sasKeyScan(std::uint32_t sc) { return sc == 0x153 || sc == 0x53 || sc == 0x14F || sc == 0x4F; }
    static bool sasKeySym(std::uint32_t ks) { return ks == 0xffff || ks == 0xff9f || ks == 0xff57 || ks == 0xff9c; }
    bool secureAttention(bool sasKey, bool pressed) {
        if (!sasKey || !opts.secureAttention || !ctrlAltHeld()) return false;
        if (pressed) {
            ++sas;
            opts.secureAttention();
        }
        return true;  // neither the press nor its release is injected
    }
    // What each held keysym pressed, so its release undoes exactly that (also across layout changes).
    struct Held { std::vector<INPUT> up; };
    std::map<std::uint32_t, Held> held;
    std::uint32_t buttons = 0;
    std::uint64_t keys = 0, pointers = 0, blocked = 0;  // metadata for the session log (never which keys)
    DWORD lastError = 0;

    // Pacing (measured on Windows 11 Notepad, which reads modifier state behind its window thread): a burst
    // "Shift down, R, Shift up" injected back to back types 'r'. A modifier change waits >= 25 ms after the last
    // ordinary key event, an ordinary key down >= 8 ms after the last modifier change or key down. Human typing is
    // slower than this and is never delayed; scripted / bunched input is spread out.
    using Clock = std::chrono::steady_clock;
    Clock::time_point lastOrdinary{}, lastOrdinaryDown{}, lastModifier{};
    bool ordinarySinceModifier = false;
    static bool isModifierScan(std::uint32_t sc) {
        const std::uint32_t c = sc & 0xff;
        return c == 0x2A || c == 0x36 || c == 0x1D || c == 0x38 || ((sc & 0x100) && (c == 0x5B || c == 0x5C));
    }
    static bool isModifierVk(WORD vk) {
        return vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LMENU || vk == VK_RMENU ||
               vk == VK_LWIN || vk == VK_RWIN || vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU;
    }
    void pace(bool modifier, bool down) {
        const auto now = Clock::now();
        Clock::time_point due = now;
        if (modifier) {
            if (ordinarySinceModifier) due = lastOrdinary + std::chrono::milliseconds(25);
        } else if (down) {
            due = std::max({due, lastOrdinaryDown + std::chrono::milliseconds(8), lastModifier + std::chrono::milliseconds(8)});
        }
        if (due > now) std::this_thread::sleep_until(due);
        const auto at = Clock::now();
        if (modifier) {
            lastModifier = at;
            ordinarySinceModifier = false;
        } else {
            lastOrdinary = at;
            ordinarySinceModifier = true;
            if (down) lastOrdinaryDown = at;
        }
    }
    // Sends keyboard events one by one, paced; other events as one batch.
    void sendKeys(std::vector<INPUT>& v) {
        for (auto& in : v) {
            if (in.type == INPUT_KEYBOARD) {
                const bool down = !(in.ki.dwFlags & KEYEVENTF_KEYUP);
                const bool mod = (in.ki.dwFlags & KEYEVENTF_SCANCODE)
                                     ? isModifierScan(in.ki.wScan | ((in.ki.dwFlags & KEYEVENTF_EXTENDEDKEY) ? 0x100u : 0u))
                                     : isModifierVk(in.ki.wVk);
                pace(mod, down);
            }
            std::vector<INPUT> one{in};
            send(one);
        }
    }

    void send(std::vector<INPUT>& v) {
        if (v.empty()) return;
        if (opts.desktopAccess == DesktopAccess::DefaultOnly && inputDesktopName() != L"Default") {
            ++dropped;
            return;
        }
        // Fewer events inserted than given: UIPI (elevated foreground window) or the secure desktop.
        if (::SendInput(static_cast<UINT>(v.size()), v.data(), sizeof(INPUT)) != v.size()) {
            ++blocked;
            lastError = ::GetLastError();
        }
    }
    bool shiftHeld() const { return held.count(0xffe1) || held.count(0xffe2); }

    // Physical key (set-1 scancode from the controller's HID usage): injected as a scancode, so the host's layout
    // makes the character and modifiers are just keys (RDP semantics). Held under its scancode.
    void scancode(std::uint32_t sc, bool pressed) {
        if (secureAttention(sasKeyScan(sc), pressed)) return;
        const std::uint32_t id = 0x80000000u | sc;
        if (!pressed) {
            if (auto it = held.find(id); it != held.end()) {
                sendKeys(it->second.up);
                held.erase(it);
            }
            return;
        }
        auto make = [&](bool down) {
            INPUT in{};
            in.type = INPUT_KEYBOARD;
            in.ki.wScan = static_cast<WORD>(sc & 0xff);
            in.ki.dwFlags = KEYEVENTF_SCANCODE | ((sc & 0x100) ? KEYEVENTF_EXTENDEDKEY : 0) | (down ? 0 : KEYEVENTF_KEYUP);
            return in;
        };
        std::vector<INPUT> down;
        if (sc & 0x200) {  // E1 (Pause): E1 1D 45 as two scancode events
            INPUT a = make(true), b = make(true);
            a.ki.wScan = 0x1D;
            down = {a, b};
        } else {
            down = {make(true)};
        }
        ++keys;
        sendKeys(down);
        held[id] = Held{{make(false)}};
    }

    void key(std::uint32_t ks, bool pressed) {
        if (secureAttention(sasKeySym(ks), pressed)) return;
        if (!pressed) {
            auto it = held.find(ks);
            if (it == held.end()) {
                if (auto k = namedKey(ks)) {
                    std::vector<INPUT> v{keyInput(k->vk, false, k->extended)};
                    sendKeys(v);
                }
                return;
            }
            sendKeys(it->second.up);
            held.erase(it);
            return;
        }
        std::vector<INPUT> down, up;
        if (auto k = namedKey(ks)) {
            down.push_back(keyInput(k->vk, true, k->extended));
            up.push_back(keyInput(k->vk, false, k->extended));
        } else if (const std::uint32_t cp = codepointOf(ks)) {
            const HKL layout = ::GetKeyboardLayout(::GetWindowThreadProcessId(::GetForegroundWindow(), nullptr));
            const SHORT r = cp <= 0xFFFF ? ::VkKeyScanExW(static_cast<WCHAR>(cp), layout) : SHORT(-1);
            const int mods = r == -1 ? 0 : (r >> 8) & 0xff;
            if (r != -1 && (mods & 6) == 0) {
                // A key of the layout: press it like a physical key; synthesise Shift only when the character needs
                // it and the controller does not hold Shift itself (and hide a held Shift for unshifted characters).
                const WORD vk = static_cast<WORD>(r & 0xff);
                const bool needShift = mods & 1, haveShift = shiftHeld();
                if (needShift && !haveShift) down.push_back(keyInput(VK_LSHIFT, true, false));
                if (!needShift && haveShift) {
                    down.push_back(keyInput(VK_LSHIFT, false, false));
                    down.push_back(keyInput(VK_RSHIFT, false, false));
                }
                down.push_back(keyInput(vk, true, false));
                if (needShift && !haveShift) down.push_back(keyInput(VK_LSHIFT, false, false));
                if (!needShift && haveShift)
                    for (std::uint32_t s : {0xffe1u, 0xffe2u})
                        if (held.count(s)) down.push_back(keyInput(s == 0xffe1u ? VK_LSHIFT : VK_RSHIFT, true, false));
                up.push_back(keyInput(vk, false, false));
            } else {
                // Not on this layout (or needs AltGr / Ctrl): type the character itself.
                WCHAR units[2];
                int n = 1;
                if (cp > 0xFFFF) {
                    units[0] = static_cast<WCHAR>(0xD800 + ((cp - 0x10000) >> 10));
                    units[1] = static_cast<WCHAR>(0xDC00 + ((cp - 0x10000) & 0x3FF));
                    n = 2;
                } else {
                    units[0] = static_cast<WCHAR>(cp);
                }
                for (int i = 0; i < n; ++i) down.push_back(unicodeInput(units[i], true));
                for (int i = 0; i < n; ++i) up.push_back(unicodeInput(units[i], false));
            }
        } else {
            return;
        }
        ++keys;
        sendKeys(down);
        held[ks] = Held{std::move(up)};
    }

    void pointer(std::int32_t x, std::int32_t y, std::uint32_t b) {
        const int vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN), vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int vw = std::max(2, ::GetSystemMetrics(SM_CXVIRTUALSCREEN)), vh = std::max(2, ::GetSystemMetrics(SM_CYVIRTUALSCREEN));
        const long sx = std::clamp<long>(originX + x, vx, vx + vw - 1), sy = std::clamp<long>(originY + y, vy, vy + vh - 1);
        std::vector<INPUT> v;
        INPUT m{};
        m.type = INPUT_MOUSE;
        m.mi.dx = static_cast<LONG>(((sx - vx) * 65535 + (vw - 1) / 2) / (vw - 1));
        m.mi.dy = static_cast<LONG>(((sy - vy) * 65535 + (vh - 1) / 2) / (vh - 1));
        m.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        v.push_back(m);
        // remotewm::v1::PointerButtonMask: 1 left, 2 right, 4 middle, 8 back (X1), 16 forward (X2).
        struct Btn { std::uint32_t bit; DWORD down, up, data; };
        static constexpr Btn kBtn[] = {{1, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, 0},
                                       {2, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP, 0},
                                       {4, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP, 0},
                                       {8, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON1},
                                       {16, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON2}};
        for (const auto& bt : kBtn)
            if ((b ^ buttons) & bt.bit) {
                INPUT c{};
                c.type = INPUT_MOUSE;
                c.mi.dwFlags = (b & bt.bit) ? bt.down : bt.up;
                c.mi.mouseData = bt.data;
                v.push_back(c);
            }
        buttons = b;
        ++pointers;
        send(v);
    }

    void wheel(std::int32_t dx, std::int32_t dy) {
        std::vector<INPUT> v;
        // 120 units per notch on both sides; positive y = away from the user (scroll up) as on Windows; positive x =
        // left (X button 6) -> negative HWHEEL.
        if (dy) {
            INPUT w{};
            w.type = INPUT_MOUSE;
            w.mi.dwFlags = MOUSEEVENTF_WHEEL;
            w.mi.mouseData = static_cast<DWORD>(std::clamp(dy, -1200, 1200));
            v.push_back(w);
        }
        if (dx) {
            INPUT w{};
            w.type = INPUT_MOUSE;
            w.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            w.mi.mouseData = static_cast<DWORD>(std::clamp(-dx, -1200, 1200));
            v.push_back(w);
        }
        send(v);
    }

    void releaseAll() {
        std::vector<INPUT> v;
        for (auto& [ks, h] : held) v.insert(v.end(), h.up.begin(), h.up.end());
        held.clear();
        send(v);
        if (buttons) {
            POINT p{};
            ::GetCursorPos(&p);
            pointer(p.x - originX, p.y - originY, 0);
        }
    }
};

// Events are applied on a thread of their own, in order: pacing (above) must never stall the network thread.
struct InjectorQueue {
    std::mutex m;
    std::condition_variable cv;
    std::deque<stream::InputEvent> q;
    bool quit = false;
    std::thread t;
};

DesktopInjector::DesktopInjector(int originX, int originY, InjectorOptions options) : impl_(std::make_unique<Impl>()) {
    impl_->originX = originX;
    impl_->originY = originY;
    impl_->opts = std::move(options);
    queue_ = std::make_unique<InjectorQueue>();
    queue_->t = std::thread([this] {
        std::unique_lock lk(queue_->m);
        for (;;) {
            queue_->cv.wait(lk, [this] { return queue_->quit || !queue_->q.empty(); });
            if (queue_->q.empty()) {
                lk.unlock();
                stream::InputEvent release;
                release.kind = stream::InputKind::ReleaseAll;
                apply(release);
                return;
            }
            const auto e = queue_->q.front();
            queue_->q.pop_front();
            lk.unlock();
            apply(e);
            lk.lock();
        }
    });
}
DesktopInjector::~DesktopInjector() { finish(); }

void DesktopInjector::finish() {
    if (!queue_->t.joinable()) return;
    {
        std::lock_guard lk(queue_->m);
        queue_->quit = true;
    }
    queue_->cv.notify_all();
    queue_->t.join();  // drains what is queued first
}

void DesktopInjector::inject(const stream::InputEvent& e) {
    {
        std::lock_guard lk(queue_->m);
        if (queue_->q.size() >= 4096) return;  // a stuck desktop must not grow memory without bound
        queue_->q.push_back(e);
    }
    queue_->cv.notify_one();
}

void DesktopInjector::apply(const stream::InputEvent& e) {
    // Attach to the allowed desktop by name so a switch between checking and attaching cannot widen access.
    const auto access = impl_->opts.desktopAccess;
    if ((access == DesktopAccess::DefaultOnly &&
         (!(e.kind == stream::InputKind::ReleaseAll || inputDesktopName() == L"Default") ||
          !attachThreadToDefaultDesktop())) ||
        (access == DesktopAccess::FollowInput && !attachThreadToInputDesktop())) {
        ++impl_->dropped;
        return;
    }
    switch (e.kind) {
        case stream::InputKind::Key:
            if (e.c) impl_->scancode(e.c, e.pressed);
            else impl_->key(static_cast<std::uint32_t>(e.a), e.pressed);
            break;
        case stream::InputKind::PointerAbs: impl_->pointer(e.a, e.b, e.c); break;
        case stream::InputKind::Wheel: impl_->wheel(e.a, e.b); break;
        case stream::InputKind::ReleaseAll: impl_->releaseAll(); break;
    }
}
void DesktopInjector::releaseAll() {
    stream::InputEvent e;
    e.kind = stream::InputKind::ReleaseAll;
    inject(e);
}
std::string DesktopInjector::stats() const {
    return "keys=" + std::to_string(impl_->keys) + " pointer=" + std::to_string(impl_->pointers) + " blocked=" +
           std::to_string(impl_->blocked) + " dropped=" + std::to_string(impl_->dropped) + " sas=" + std::to_string(impl_->sas) +
           " last_error=" + std::to_string(impl_->lastError);
}

}  // namespace remotewm::host::win
