// How the Windows backend injects keys (win_backend.cpp sendKey / keyDown). Pure, no <windows.h>, so that the
// decisions are unit-tested on Linux (hosts/remotewm-host/windows/tests/key_plan_test.cpp).
//
// Modifier timing (ModifierSettle): Windows 11 Notepad derives a key's character from the modifier state at the
// time it gets round to the key, not from the state the key was injected with. Typed in a burst (the shell's
// `--script text`, or interactive keys that arrive bunched up), "AbC >x !Y" came out as "AbC .x 1y": Shift went
// up (or down) before Notepad had read the key in front of it. Paced, the same chords were right, and Windows
// Terminal got the burst byte-exact. Waiting for the window's thread alone (a sent WM_NULL) was not enough:
// Notepad's text input runs behind its window thread. So injected keys are paced (InputPacer).
//
// A character the layout has a key for goes in as that virtual key, with Shift / AltGr as the character needs
// (applications that act on WM_KEYDOWN see real keys; VK_PACKET is not an option for those: Windows 11 Notepad
// even turned bursts of VK_PACKET into wrong characters). Only characters the layout cannot type go in as
// KEYEVENTF_UNICODE, and not in shortcuts. The controller's Shift is honoured for what it typed ('A' vs 'a'):
// the character decides whether Shift is down for the key.
#pragma once
#include <cstdint>

namespace remotewm::host::win {

struct CharKeyPlan {
    enum class Kind { VirtualKey, Unicode, Unsupported } kind = Kind::Unsupported;
    std::uint8_t vk = 0;            // VirtualKey: the key
    bool shift = false;             // VirtualKey: Shift must be down around the key
    bool altGr = false;             // VirtualKey: Ctrl + right Alt around the key
    bool releaseHeldShift = false;  // VirtualKey: the controller's held Shift is lifted around the key
    // VirtualKey with no modifier change: a plain press, held until its release (otherwise a tap).
    bool plainPress() const { return kind == Kind::VirtualKey && !shift && !altGr && !releaseHeldShift; }
};

// vkScan: VkKeyScanExW(character, layout) (-1 / 0xffff: the layout has no key for it; ignored for characters
// above U+FFFF, pass -1). capsLock: Caps Lock is on. alpha: IsCharAlphaW(character). shiftHeld: Shift is down
// on behalf of the controller. shortcut: the controller wants Ctrl / Alt / Super with this key.
constexpr CharKeyPlan planCharKey(int vkScan, bool capsLock, bool alpha, bool shiftHeld, bool shortcut) {
    CharKeyPlan p;
    const unsigned scan = static_cast<unsigned>(vkScan) & 0xffffu;
    const unsigned lo = scan & 0xffu, hi = (scan >> 8) & 0xffu;
    // No key on this layout, or one that needs Hankaku / layout-specific shift states.
    const bool usable = vkScan != -1 && scan != 0xffffu && lo != 0xffu && (hi & 0x38u) == 0;
    if (!usable) {
        p.kind = shortcut ? CharKeyPlan::Kind::Unsupported : CharKeyPlan::Kind::Unicode;
        return p;
    }
    bool needShift = (hi & 1u) != 0;
    const bool needAltGr = (hi & 6u) == 6u;
    if (capsLock && alpha) needShift = !needShift;  // Caps Lock inverts Shift for letters
    p.kind = CharKeyPlan::Kind::VirtualKey;
    p.vk = static_cast<std::uint8_t>(lo);
    // Shift is what the character needs (Ctrl+Shift+A is Ctrl + 'A'; Ctrl+'a' must not carry Shift).
    p.shift = needShift && !shiftHeld;
    p.releaseHeldShift = !needShift && shiftHeld;
    p.altGr = needAltGr;
    return p;
}

// Pacing of injected keys (times in microseconds of any monotonic clock). Bursts are spread out the way a fast
// keyboard would deliver them, so that the target never builds up a backlog of keys whose character it reads
// with a later modifier state; keys that arrive at typing speed are never delayed:
//   - an ordinary key press follows the previous ordinary press by at least kKeyGapUs, and a modifier change
//     by at least kKeyGapUs;
//   - a modifier (Shift, Ctrl, Alt, Win) changing state after ordinary keys follows the last of them by at least
//     kModifierGapUs (and the backend also waits for the target window's thread: WinBackend::pace).
// A burst of mixed-case text goes in at roughly 50-100 characters per second.
class InputPacer {
public:
    static constexpr std::int64_t kKeyGapUs = 10000;
    static constexpr std::int64_t kModifierGapUs = 40000;

    // How long to wait before injecting this key event at `nowUs`; then call injected() with the time it went in.
    constexpr std::int64_t delayUs(bool modifier, bool down, std::int64_t nowUs) const {
        std::int64_t due = nowUs;
        if (modifier) {
            if (ordinarySince_) due = lastOrdinaryUs_ + kModifierGapUs;
        } else if (down) {
            if (haveOrdinaryDown_) due = lastOrdinaryDownUs_ + kKeyGapUs;
            if (haveModifier_ && lastModifierUs_ + kKeyGapUs > due) due = lastModifierUs_ + kKeyGapUs;
        }
        return due > nowUs ? due - nowUs : 0;
    }
    // Whether this modifier event comes after ordinary keys (the backend then also waits for the target window's
    // thread).
    constexpr bool modifierAfterKeys(bool modifier) const { return modifier && ordinarySince_; }
    constexpr void injected(bool modifier, bool down, std::int64_t atUs) {
        if (modifier) {
            ordinarySince_ = false;
            haveModifier_ = true;
            lastModifierUs_ = atUs;
            return;
        }
        ordinarySince_ = true;
        lastOrdinaryUs_ = atUs;
        if (down) {
            haveOrdinaryDown_ = true;
            lastOrdinaryDownUs_ = atUs;
        }
    }

private:
    bool ordinarySince_ = false, haveOrdinaryDown_ = false, haveModifier_ = false;
    std::int64_t lastOrdinaryUs_ = 0, lastOrdinaryDownUs_ = 0, lastModifierUs_ = 0;
};

}  // namespace remotewm::host::win
