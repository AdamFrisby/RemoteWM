// Keyboard path to a macOS Screen Sharing server, at the encoder level: shell modifier profile
// (remotewm::input::makeModifierProfile, what the shell applies before sending) -> the fields the shell puts on the
// wire (control characters are never sent as unicode) -> the worker's encodeRfbKey -> RFB KeyEvent bytes.
//
// Expected macOS server mapping (X keysyms; unverified on a real Mac, see workers/vnc/README.md):
// Super_L/Super_R (0xFFEB/0xFFEC) = Command, Alt_L/Alt_R (0xFFE9/0xFFEA) = Option, Control_L (0xFFE3) = Control.
#include <gtest/gtest.h>

#include "remotewm/input/encoders.h"
#include "remotewm/input/modifier_profile.h"
#include "test_support.h"

using namespace remotewm;
using namespace remotewm::rfb::test;
namespace in = remotewm::input;

namespace {

constexpr std::uint32_t kCtrlL = 0xFFE3, kAltL = 0xFFE9, kSuperL = 0xFFEB, kSuperR = 0xFFEC, kCtrlR = 0xFFE4;

// One key event as the worker receives it after the shell applied `profile`.
std::vector<in::RfbKeyEvent> throughShell(const in::ModifierProfile& profile, in::Usage usage, bool pressed,
                                          std::uint32_t mods, char32_t unicode = 0) {
    in::KeyEvent ev;
    ev.usage = usage;
    ev.pressed = pressed;
    ev.modifiers = mods;
    ev.unicode = unicode;
    ev = profile.translate(ev);
    const bool modifierKey = ev.usage >= in::key::LeftCtrl && ev.usage <= in::key::RightGui;
    if (modifierKey || ev.unicode < 0x20 || ev.unicode == 0x7f)
        ev.unicode = 0;  // as CoreBackend::sendKey
    return in::encodeRfbKey(ev, in::KeyboardMode::Physical);
}

// Wire bytes the session emits for a sequence of keysym events.
Bytes wire(const std::vector<in::RfbKeyEvent>& events) {
    Harness h(8, 8);
    for (const auto& e : events)
        EXPECT_TRUE(h.session.sendKey(e.keysym, e.down));
    Bytes b;
    b.raw(h.session.output());
    return b;
}

Bytes keyMsg(std::uint32_t keysym, bool down) {
    return Bytes().u8(4).u8(down ? 1 : 0).u16(0).u32(keysym);
}

}  // namespace

TEST(MacKeys, CtrlCommandSwapProducesCommandC) {
    // Default for a PC controller and a Mac endpoint: swap_command_ctrl on -> preset mac-ctrl-cmd.
    const auto p = in::makeModifierProfile(in::ModifierPreset::MacFromPcCtrlAsCommand, in::TargetOs::MacOs);
    std::vector<in::RfbKeyEvent> seq;
    auto add = [&](const std::vector<in::RfbKeyEvent>& v) { seq.insert(seq.end(), v.begin(), v.end()); };
    add(throughShell(p, in::key::LeftCtrl, true, in::ModCtrl));
    add(throughShell(p, in::key::C, true, in::ModCtrl, U'\x03'));
    add(throughShell(p, in::key::C, false, in::ModCtrl, U'\x03'));
    add(throughShell(p, in::key::LeftCtrl, false, 0));
    EXPECT_EQ(
        wire(seq),
        Bytes().raw(keyMsg(kSuperL, true)).raw(keyMsg('c', true)).raw(keyMsg('c', false)).raw(keyMsg(kSuperL, false)));
    // Right Ctrl -> right Command; the Windows key becomes Control; Alt stays Option.
    EXPECT_EQ(throughShell(p, in::key::RightCtrl, true, in::ModCtrl), (std::vector<in::RfbKeyEvent>{{kSuperR, true}}));
    EXPECT_EQ(throughShell(p, in::key::LeftGui, true, in::ModSuper), (std::vector<in::RfbKeyEvent>{{kCtrlL, true}}));
    EXPECT_EQ(throughShell(p, in::key::RightGui, true, in::ModSuper), (std::vector<in::RfbKeyEvent>{{kCtrlR, true}}));
    EXPECT_EQ(throughShell(p, in::key::LeftAlt, true, in::ModAlt), (std::vector<in::RfbKeyEvent>{{kAltL, true}}));
}

TEST(MacKeys, CommandShortcutsKeepTheirBaseCharacter) {
    const auto p = in::makeModifierProfile(in::ModifierPreset::MacFromPcCtrlAsCommand, in::TargetOs::MacOs);
    // Ctrl+Shift+Z on the PC -> Command+Shift+Z: the letter is the shifted base character.
    EXPECT_EQ(throughShell(p, in::key::Z, true, in::ModCtrl | in::ModShift, U'\x1A'),
              (std::vector<in::RfbKeyEvent>{{'Z', true}}));
    // Ctrl+Space (Spotlight on a Mac when swapped) and Ctrl+Tab (app switcher).
    EXPECT_EQ(throughShell(p, in::key::Space, true, in::ModCtrl, U' '), (std::vector<in::RfbKeyEvent>{{' ', true}}));
    EXPECT_EQ(throughShell(p, in::key::Tab, true, in::ModCtrl), (std::vector<in::RfbKeyEvent>{{0xFF09, true}}));
}

TEST(MacKeys, OtherPresets) {
    // swap off / "physical": PC Ctrl stays Control, Super (Windows key) is Command.
    const auto phys = in::makeModifierProfile(in::ModifierPreset::Physical, in::TargetOs::MacOs);
    EXPECT_EQ(throughShell(phys, in::key::LeftCtrl, true, in::ModCtrl), (std::vector<in::RfbKeyEvent>{{kCtrlL, true}}));
    EXPECT_EQ(throughShell(phys, in::key::LeftGui, true, in::ModSuper),
              (std::vector<in::RfbKeyEvent>{{kSuperL, true}}));
    // mac-from-pc: Alt (next to space) -> Command, Windows key -> Option.
    const auto pos = in::makeModifierProfile(in::ModifierPreset::MacFromPc, in::TargetOs::MacOs);
    EXPECT_EQ(throughShell(pos, in::key::LeftAlt, true, in::ModAlt), (std::vector<in::RfbKeyEvent>{{kSuperL, true}}));
    EXPECT_EQ(throughShell(pos, in::key::LeftGui, true, in::ModSuper), (std::vector<in::RfbKeyEvent>{{kAltL, true}}));
    // The swap applies to Mac targets only.
    const auto lin = in::makeModifierProfile(in::ModifierPreset::MacFromPcCtrlAsCommand, in::TargetOs::Linux);
    EXPECT_EQ(throughShell(lin, in::key::LeftCtrl, true, in::ModCtrl), (std::vector<in::RfbKeyEvent>{{kCtrlL, true}}));
}
