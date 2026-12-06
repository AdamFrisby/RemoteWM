#include <gtest/gtest.h>

#include "remotewm/input/encoders.h"
#include "remotewm/input/keymap.h"
#include "remotewm/input/modifier_profile.h"
#include "remotewm/input/platform_adapter.h"
#include "remotewm/input/pointer.h"

using namespace remotewm;
using namespace remotewm::input;

namespace {
KeyEvent kev(Usage u, bool pressed, std::uint32_t mods = 0, char32_t uni = 0) {
    KeyEvent e;
    e.usage = u;
    e.pressed = pressed;
    e.modifiers = mods;
    e.unicode = uni;
    return e;
}
KeyEvent text(char32_t c) {
    KeyEvent e;
    e.pressed = true;
    e.unicode = c;
    return e;
}
using RK = RdpKeyEvent;
using FK = RfbKeyEvent;
}  // namespace

// ---- modifier profiles (§12.9, §39.5 Mac<->PC rows) ----
TEST(ModifierProfile, PhysicalAndNativeAreIdentity) {
    for (auto preset : {ModifierPreset::Physical, ModifierPreset::NativeTarget, ModifierPreset::PcFromMac})
        for (auto os : {TargetOs::Windows, TargetOs::Linux, TargetOs::MacOs}) {
            auto p = makeModifierProfile(preset, os);
            for (std::uint16_t i = 0xE0; i <= 0xE7; ++i)
                EXPECT_EQ(p.translateUsage(hidKey(i)), hidKey(i));
            EXPECT_EQ(p.translateUsage(key::A), key::A);
            EXPECT_EQ(p.translateModifiers(ModSuper | ModShift), ModSuper | ModShift);
        }
}

TEST(ModifierProfile, PcKeyboardControllingMac) {
    auto p = makeModifierProfile(ModifierPreset::MacFromPc, TargetOs::MacOs);
    EXPECT_EQ(p.translateUsage(key::LeftAlt), key::LeftGui);  // key next to space -> Command
    EXPECT_EQ(p.translateUsage(key::LeftGui), key::LeftAlt);  // Windows key -> Option
    EXPECT_EQ(p.translateUsage(key::RightAlt), key::RightGui);
    EXPECT_EQ(p.translateUsage(key::LeftCtrl), key::LeftCtrl);
    // Alt+C on the PC keyboard arrives as Command+C.
    auto e = p.translate(kev(key::C, true, ModAlt | ModShift, U'C'));
    EXPECT_EQ(e.usage, key::C);
    EXPECT_EQ(e.modifiers, ModSuper | ModShift);
    // AltGr is preserved for text entry.
    e = p.translate(kev(key::RightAlt, true, ModAltGr));
    EXPECT_EQ(e.usage, key::RightAlt);
    // Preset is a no-op for non-mac targets.
    EXPECT_EQ(makeModifierProfile(ModifierPreset::MacFromPc, TargetOs::Linux).translateUsage(key::LeftAlt),
              key::LeftAlt);
}

TEST(ModifierProfile, MacKeyboardControllingPc) {
    auto p = makeModifierProfile(ModifierPreset::PcFromMac, TargetOs::Windows);
    EXPECT_EQ(p.translateUsage(key::LeftGui), key::LeftGui);  // Command -> Windows key
    EXPECT_EQ(p.translateUsage(key::LeftAlt), key::LeftAlt);  // Option -> Alt
    auto q = makeModifierProfile(ModifierPreset::PcFromMacCommandAsCtrl, TargetOs::Linux);
    auto e = q.translate(kev(key::C, true, ModSuper));
    EXPECT_EQ(e.modifiers, ModCtrl);
    EXPECT_EQ(q.translateUsage(key::LeftGui), key::LeftCtrl);
    EXPECT_EQ(q.translateUsage(key::LeftCtrl), key::LeftGui);
    auto ev = kev(key::LeftGui, true, ModSuper);
    ev.platformScancode = 133;
    e = q.translate(ev);
    EXPECT_EQ(e.usage, key::LeftCtrl);
    EXPECT_EQ(e.platformScancode, 0u);
}

TEST(ModifierProfile, PcKeyboardControllingMacCtrlAsCommand) {
    auto p = makeModifierProfile(ModifierPreset::MacFromPcCtrlAsCommand, TargetOs::MacOs);
    EXPECT_EQ(p.translateUsage(key::LeftCtrl), key::LeftGui);
    EXPECT_EQ(p.translateUsage(key::RightCtrl), key::RightGui);
    EXPECT_EQ(p.translateUsage(key::LeftGui), key::LeftCtrl);
    EXPECT_EQ(p.translateUsage(key::LeftAlt), key::LeftAlt);  // Alt stays Option
    // Ctrl+C on the PC keyboard arrives as Command+C; Win+C as Control+C (terminal interrupt).
    auto e = p.translate(kev(key::C, true, ModCtrl));
    EXPECT_EQ(e.modifiers, ModSuper);
    e = p.translate(kev(key::C, true, ModSuper));
    EXPECT_EQ(e.modifiers, ModCtrl);
    // No-op for non-mac targets.
    auto q = makeModifierProfile(ModifierPreset::MacFromPcCtrlAsCommand, TargetOs::Linux);
    EXPECT_EQ(q.translateUsage(key::LeftCtrl), key::LeftCtrl);
}

TEST(ModifierProfile, CustomRemap) {
    ModifierProfile p;
    p.remap(key::RightCtrl, key::RightGui);
    p.remap(key::A, key::B);  // non-modifiers ignored
    EXPECT_EQ(p.preset, ModifierPreset::Custom);
    EXPECT_EQ(p.translateUsage(key::RightCtrl), key::RightGui);
    EXPECT_EQ(p.translateUsage(key::A), key::A);
}

// ---- special keys (§12.10) ----
TEST(SpecialKeys, SequencesAreBalancedAndUnsupportedExplained) {
    for (int k = 0; k <= static_cast<int>(SpecialKey::CtrlAltFunctionKey); ++k)
        for (auto os : {TargetOs::Windows, TargetOs::Linux, TargetOs::MacOs})
            for (auto proto : {Protocol::Rdp, Protocol::Rfb}) {
                auto r = specialKeySequence(static_cast<SpecialKey>(k), os, proto, 5);
                if (!r) {
                    EXPECT_EQ(r.error().code, ErrorCode::Unsupported);
                    EXPECT_FALSE(r.error().message.empty());
                    continue;
                }
                int depth = 0;
                for (auto& s : r->strokes)
                    depth += s.pressed ? 1 : -1;
                EXPECT_EQ(depth, 0);
                EXPECT_FALSE(r->strokes.empty());
                EXPECT_TRUE(r->strokes.front().pressed);
                for (auto& s : r->strokes)
                    EXPECT_NE(keyInfo(s.usage), nullptr);
            }
    auto cad = specialKeySequence(SpecialKey::CtrlAltDelete, TargetOs::Windows, Protocol::Rdp);
    ASSERT_TRUE(cad);
    EXPECT_EQ(cad->strokes[0], (KeyStroke{key::LeftCtrl, true}));
    EXPECT_EQ(cad->strokes[2], (KeyStroke{key::Delete, true}));
    EXPECT_EQ(cad->strokes[5], (KeyStroke{key::LeftCtrl, false}));
    EXPECT_FALSE(specialKeySequence(SpecialKey::CtrlAltDelete, TargetOs::MacOs, Protocol::Rfb));
    EXPECT_FALSE(specialKeySequence(SpecialKey::CommandSpace, TargetOs::Windows, Protocol::Rdp));
    EXPECT_FALSE(specialKeySequence(SpecialKey::CtrlAltBackspace, TargetOs::Windows, Protocol::Rdp));
    EXPECT_EQ(specialKeySequence(SpecialKey::AltTab, TargetOs::MacOs, Protocol::Rfb)->strokes[0].usage, key::LeftGui);
    EXPECT_EQ(specialKeySequence(SpecialKey::FunctionKey, TargetOs::Linux, Protocol::Rfb, 12)->strokes[0].usage,
              key::F12);
    EXPECT_EQ(specialKeySequence(SpecialKey::FunctionKey, TargetOs::Linux, Protocol::Rfb, 13)->strokes[0].usage,
              key::F13);
    EXPECT_EQ(specialKeySequence(SpecialKey::FunctionKey, TargetOs::Linux, Protocol::Rfb, 99).error().code,
              ErrorCode::InvalidArgument);
    auto evs = strokesToKeyEvents(cad->strokes);
    EXPECT_EQ(evs[2].modifiers, ModCtrl | ModAlt);
    EXPECT_EQ(evs[5].modifiers, 0u);
}

// ---- RDP key encoding ----
TEST(RdpEncoder, PhysicalScancodes) {
    using namespace rdp;
    EXPECT_EQ(encodeRdpKey(kev(key::A, true), KeyboardMode::Physical), (std::vector<RK>{{false, 0, 0x1E}}));
    auto rep = kev(key::A, true);
    rep.repeat = true;
    EXPECT_EQ(encodeRdpKey(rep, KeyboardMode::Physical), (std::vector<RK>{{false, KbdFlagsDown, 0x1E}}));
    EXPECT_EQ(encodeRdpKey(kev(key::A, false), KeyboardMode::Physical),
              (std::vector<RK>{{false, KbdFlagsRelease, 0x1E}}));
    EXPECT_EQ(encodeRdpKey(kev(key::RightCtrl, true), KeyboardMode::Physical),
              (std::vector<RK>{{false, KbdFlagsExtended, 0x1D}}));
    EXPECT_EQ(encodeRdpKey(kev(key::Delete, false), KeyboardMode::Physical),
              (std::vector<RK>{{false, KbdFlagsExtended | KbdFlagsRelease, 0x53}}));
    EXPECT_EQ(encodeRdpKey(kev(key::Pause, true), KeyboardMode::Physical),
              (std::vector<RK>{{false, KbdFlagsExtended1, 0x1D}, {false, 0, 0x45}}));
    EXPECT_TRUE(encodeRdpKey(kev(hidKey(0x03), true), KeyboardMode::Physical).empty());
    EXPECT_TRUE(encodeRdpKey(text(U'é'), KeyboardMode::Physical).empty());
}

// §39.5: German/French layouts, AltGr, dead keys, Japanese IME.
TEST(RdpEncoder, KeyboardMatrix) {
    using namespace rdp;
    // German QWERTZ: the key at the US "Y" position types 'z'. Physical mode forwards the position.
    EXPECT_EQ(encodeRdpKey(kev(key::Y, true, 0, U'z'), KeyboardMode::Physical), (std::vector<RK>{{false, 0, 0x15}}));
    // Text mode forwards the character instead.
    EXPECT_EQ(encodeRdpKey(kev(key::Y, true, 0, U'z'), KeyboardMode::Text), (std::vector<RK>{{true, 0, U'z'}}));
    EXPECT_EQ(encodeRdpKey(kev(key::Y, false, 0, U'z'), KeyboardMode::Text),
              (std::vector<RK>{{true, KbdFlagsRelease, U'z'}}));
    // French AZERTY: Ctrl+A (physical Q position) stays a physical shortcut even in text mode.
    EXPECT_EQ(encodeRdpKey(kev(key::Q, true, ModCtrl, 0x01), KeyboardMode::Text), (std::vector<RK>{{false, 0, 0x10}}));
    // AltGr+Q = '@' on German: physical -> RightAlt scancode + Q scancode; text -> unicode '@'.
    EXPECT_EQ(encodeRdpKey(kev(key::RightAlt, true, ModAltGr), KeyboardMode::Physical),
              (std::vector<RK>{{false, KbdFlagsExtended, 0x38}}));
    EXPECT_EQ(encodeRdpKey(kev(key::Q, true, ModAltGr, U'@'), KeyboardMode::Physical),
              (std::vector<RK>{{false, 0, 0x10}}));
    EXPECT_EQ(encodeRdpKey(kev(key::Q, true, ModAltGr, U'@'), KeyboardMode::Text), (std::vector<RK>{{true, 0, U'@'}}));
    // Dead key: physical forwards the key; text mode waits for the composed commit.
    auto dead = kev(key::Equal, true, 0, 0x0301);
    dead.deadKey = true;
    EXPECT_EQ(encodeRdpKey(dead, KeyboardMode::Physical).size(), 1u);
    EXPECT_TRUE(encodeRdpKey(dead, KeyboardMode::Text).empty());
    EXPECT_EQ(encodeRdpKey(text(U'é'), KeyboardMode::Text),
              (std::vector<RK>{{true, 0, 0xE9}, {true, KbdFlagsRelease, 0xE9}}));
    // Japanese IME commit goes through the Unicode path in combined mode; keys stay physical.
    EXPECT_EQ(encodeRdpKey(text(U'日'), KeyboardMode::Combined),
              (std::vector<RK>{{true, 0, 0x65E5}, {true, KbdFlagsRelease, 0x65E5}}));
    EXPECT_EQ(encodeRdpKey(kev(key::A, true, 0, U'a'), KeyboardMode::Combined), (std::vector<RK>{{false, 0, 0x1E}}));
    EXPECT_EQ(encodeRdpKey(kev(key::Henkan, true), KeyboardMode::Combined), (std::vector<RK>{{false, 0, 0x79}}));
    // Non-BMP -> surrogate pair.
    auto emoji = encodeRdpKey(text(0x1F600), KeyboardMode::Combined);
    ASSERT_EQ(emoji.size(), 4u);
    EXPECT_EQ(emoji[0].code, 0xD83D);
    EXPECT_EQ(emoji[1].code, 0xDE00);
    EXPECT_TRUE(encodeRdpKey(text(0xD800), KeyboardMode::Text).empty());
    // UK ISO key and non-text keys stay physical in text mode.
    EXPECT_EQ(encodeRdpKey(kev(key::NonUsBackslash, true), KeyboardMode::Physical),
              (std::vector<RK>{{false, 0, 0x56}}));
    EXPECT_EQ(encodeRdpKey(kev(key::Left, true), KeyboardMode::Text),
              (std::vector<RK>{{false, KbdFlagsExtended, 0x4B}}));
}

// ---- RFB key encoding ----
TEST(RfbEncoder, KeysymsAndMatrix) {
    EXPECT_EQ(encodeRfbKey(kev(key::Enter, true), KeyboardMode::Physical), (std::vector<FK>{{0xFF0D, true}}));
    EXPECT_EQ(encodeRfbKey(kev(key::LeftCtrl, false), KeyboardMode::Physical), (std::vector<FK>{{0xFFE3, false}}));
    EXPECT_EQ(encodeRfbKey(kev(key::RightShift, true), KeyboardMode::Physical), (std::vector<FK>{{0xFFE2, true}}));
    EXPECT_EQ(encodeRfbKey(kev(key::Kp1 + 4, true, ModNumLock, U'5'), KeyboardMode::Physical),
              (std::vector<FK>{{0xFFB5, true}}));
    EXPECT_EQ(encodeRfbKey(kev(key::F5, true), KeyboardMode::Text), (std::vector<FK>{{0xFFC2, true}}));
    // Printable: unicode wins (German Y position types 'z'; shifted 'A').
    EXPECT_EQ(encodeRfbKey(kev(key::Y, true, 0, U'z'), KeyboardMode::Physical), (std::vector<FK>{{'z', true}}));
    EXPECT_EQ(encodeRfbKey(kev(key::A, true, ModShift, U'A'), KeyboardMode::Physical), (std::vector<FK>{{'A', true}}));
    // Ctrl+C reports a control char: fall back to the layout-independent US symbol.
    EXPECT_EQ(encodeRfbKey(kev(key::C, true, ModCtrl, 0x03), KeyboardMode::Physical), (std::vector<FK>{{'c', true}}));
    EXPECT_EQ(encodeRfbKey(kev(key::Digit2, true, ModShift), KeyboardMode::Physical), (std::vector<FK>{{'@', true}}));
    // AltGr.
    RfbKeyOptions altgr;
    altgr.rightAltIsAltGr = true;
    EXPECT_EQ(encodeRfbKey(kev(key::RightAlt, true, ModAltGr), KeyboardMode::Physical, altgr),
              (std::vector<FK>{{0xFE03, true}}));
    EXPECT_EQ(encodeRfbKey(kev(key::RightAlt, true), KeyboardMode::Physical), (std::vector<FK>{{0xFFEA, true}}));
    EXPECT_EQ(encodeRfbKey(kev(key::E, true, ModAltGr, U'€'), KeyboardMode::Physical),
              (std::vector<FK>{{0x010020AC, true}}));
    // Dead keys: dead keysym in physical mode; suppressed when text commits are forwarded.
    auto dead = kev(key::Equal, true, 0, 0x0301);
    dead.deadKey = true;
    EXPECT_EQ(encodeRfbKey(dead, KeyboardMode::Physical), (std::vector<FK>{{0xFE51, true}}));
    EXPECT_TRUE(encodeRfbKey(dead, KeyboardMode::Combined).empty());
    EXPECT_TRUE(encodeRfbKey(text(U'é'), KeyboardMode::Physical).empty());
    EXPECT_EQ(encodeRfbKey(text(U'é'), KeyboardMode::Combined), (std::vector<FK>{{0xE9, true}, {0xE9, false}}));
    // Japanese IME commit: Unicode keysym fallback.
    EXPECT_EQ(encodeRfbKey(text(U'日'), KeyboardMode::Combined),
              (std::vector<FK>{{0x010065E5, true}, {0x010065E5, false}}));
    EXPECT_EQ(encodeRfbKey(kev(key::KanaMode, true), KeyboardMode::Combined), (std::vector<FK>{{0xFF27, true}}));
    // Mac Command key from a Mac keyboard -> Super_L.
    EXPECT_EQ(encodeRfbKey(kev(key::LeftGui, true, ModSuper), KeyboardMode::Physical),
              (std::vector<FK>{{0xFFEB, true}}));
    // Press and release produce the same keysym when the release mirrors the press event.
    auto press = kev(key::Q, true, ModAltGr, U'@');
    auto release = press;
    release.pressed = false;
    EXPECT_EQ(encodeRfbKey(press, KeyboardMode::Physical)[0].keysym,
              encodeRfbKey(release, KeyboardMode::Physical)[0].keysym);
}

// ---- pointer encoding ----
TEST(PointerEncoder, Rfb) {
    PointerEvent e;
    e.kind = PointerEvent::Kind::Button;
    e.button = PointerButton::Left;
    e.pressed = true;
    e.x = 10;
    e.y = 20;
    auto r = encodeRfbPointer(e, 0);
    EXPECT_EQ(r.events, (std::vector<RfbPointerEvent>{{1, 10, 20}}));
    EXPECT_EQ(r.heldMask, 1);
    e.button = PointerButton::Right;
    r = encodeRfbPointer(e, r.heldMask);
    EXPECT_EQ(r.heldMask, 5);
    e.button = PointerButton::Middle;
    EXPECT_EQ(encodeRfbPointer(e, 0).heldMask, 2);
    PointerEvent m;
    m.x = -5;
    m.y = 70000;
    r = encodeRfbPointer(m, 5);
    EXPECT_EQ(r.events, (std::vector<RfbPointerEvent>{{5, 0, 65535}}));
    PointerEvent w;
    w.kind = PointerEvent::Kind::Wheel;
    w.wheelY = 240;
    w.x = 1;
    w.y = 2;
    r = encodeRfbPointer(w, 1);
    EXPECT_EQ(r.events, (std::vector<RfbPointerEvent>{{9, 1, 2}, {1, 1, 2}, {9, 1, 2}, {1, 1, 2}}));
    EXPECT_EQ(r.heldMask, 1);
    w.wheelY = -120;
    EXPECT_EQ(encodeRfbPointer(w, 0).events, (std::vector<RfbPointerEvent>{{16, 1, 2}, {0, 1, 2}}));
    w.wheelY = 0;
    w.wheelX = -30;
    EXPECT_EQ(encodeRfbPointer(w, 0).events, (std::vector<RfbPointerEvent>{{32, 1, 2}, {0, 1, 2}}));
    w.wheelX = 120;
    EXPECT_EQ(encodeRfbPointer(w, 0).events[0].buttonMask, 64);
    e.button = PointerButton::Left;
    e.pressed = false;
    EXPECT_EQ(encodeRfbPointer(e, 5).heldMask, 4);
}

TEST(PointerEncoder, Rdp) {
    using namespace rdp;
    using K = RdpPointerEvent::Kind;
    PointerEvent m;
    m.x = 100;
    m.y = 200;
    m.dx = 3;
    m.dy = -4;
    EXPECT_EQ(encodeRdpPointer(m), (std::vector<RdpPointerEvent>{{K::Mouse, PtrFlagsMove, 100, 200}}));
    EXPECT_EQ(encodeRdpPointer(m, true), (std::vector<RdpPointerEvent>{{K::Relative, PtrFlagsMove, 3, -4}}));
    PointerEvent b;
    b.kind = PointerEvent::Kind::Button;
    b.button = PointerButton::Left;
    b.pressed = true;
    b.x = 1;
    b.y = 2;
    EXPECT_EQ(encodeRdpPointer(b), (std::vector<RdpPointerEvent>{{K::Mouse, 0x9000, 1, 2}}));
    b.pressed = false;
    b.button = PointerButton::Right;
    EXPECT_EQ(encodeRdpPointer(b), (std::vector<RdpPointerEvent>{{K::Mouse, 0x2000, 1, 2}}));
    b.button = PointerButton::Middle;
    b.pressed = true;
    EXPECT_EQ(encodeRdpPointer(b)[0].flags, 0xC000);
    b.button = PointerButton::Back;
    EXPECT_EQ(encodeRdpPointer(b), (std::vector<RdpPointerEvent>{{K::ExtendedMouse, 0x8001, 1, 2}}));
    b.button = PointerButton::Forward;
    b.pressed = false;
    EXPECT_EQ(encodeRdpPointer(b)[0].flags, 0x0002);
    EXPECT_EQ(rdpWheelRotation(120), 0x0078);
    EXPECT_EQ(rdpWheelRotation(-120), 0x0188);
    EXPECT_EQ(rdpWheelRotation(1000), 0x00FF);
    EXPECT_EQ(rdpWheelRotation(-1000), 0x0101);
    PointerEvent w;
    w.kind = PointerEvent::Kind::Wheel;
    w.wheelY = -120;
    EXPECT_EQ(encodeRdpPointer(w), (std::vector<RdpPointerEvent>{{K::Mouse, 0x0388, 0, 0}}));
    w.wheelY = 120;
    EXPECT_EQ(encodeRdpPointer(w)[0].flags, 0x0278);
    w.wheelY = 0;
    w.wheelX = 120;
    EXPECT_EQ(encodeRdpPointer(w)[0].flags, 0x0478);
    w.wheelX = 0;
    w.wheelY = 600;
    auto many = encodeRdpPointer(w);
    ASSERT_EQ(many.size(), 3u);
    EXPECT_EQ(many[2].flags, PtrFlagsWheel | 90);
}

// ---- hover policy / pointer mode / adapter ----
TEST(HoverFocus, DisabledByDefaultAndDwell) {
    const SessionId a = SessionId::generate(), b = SessionId::generate();
    HoverFocusPolicy off;
    off.onPointer(b, a, false, false, 0);
    EXPECT_FALSE(off.poll(1'000'000'000).has_value());
    HoverFocusPolicy h({true, 100});
    h.onPointer(b, a, false, false, 0);
    EXPECT_EQ(h.candidate(), b);
    EXPECT_FALSE(h.poll(99).has_value());
    EXPECT_EQ(h.poll(100), b);
    EXPECT_FALSE(h.poll(200).has_value());  // one-shot
    h.onPointer(b, a, true, false, 300);    // drag
    EXPECT_FALSE(h.poll(1000).has_value());
    h.onPointer(b, a, false, true, 300);  // captured
    EXPECT_FALSE(h.poll(1000).has_value());
    h.onPointer(b, a, false, false, 1000);
    h.onPointer(std::nullopt, a, false, false, 1050);  // onto chrome
    EXPECT_FALSE(h.poll(2000).has_value());
    h.onPointer(b, a, false, false, 2000);
    h.onPointer(b, a, false, false, 2090);  // continued motion does not restart the dwell
    EXPECT_EQ(h.poll(2100), b);
}

TEST(PointerMode, RelativeNeedsCapability) {
    PointerModeState s;
    EXPECT_EQ(s.enterCapture(true, false).error().code, ErrorCode::Unsupported);
    EXPECT_FALSE(s.captured());
    EXPECT_TRUE(s.enterCapture(true, true).has_value());
    EXPECT_EQ(s.mode(), PointerMode::Relative);
    s.release();
    EXPECT_FALSE(s.captured());
    EXPECT_EQ(s.mode(), PointerMode::Absolute);
}

TEST(PlatformAdapter, NullAdapterNeverFakesSuccess) {
    NullInputPlatformAdapter n;
    IInputPlatformAdapter& a = n;
    const auto caps = a.capabilities();
    EXPECT_FALSE(caps.globalShortcuts || caps.keyboardGrab || caps.inputCapture || caps.guaranteedEscapeChord);
    EXPECT_EQ(a.registerGlobalShortcut("workspace.overview", {key::Space, ModSuper}).error().code,
              ErrorCode::Unsupported);
    EXPECT_EQ(a.setSystemShortcutsInhibited(true).error().code, ErrorCode::Unsupported);
    EXPECT_EQ(a.setPointerCaptured(true, false).error().code, ErrorCode::Unsupported);
}
