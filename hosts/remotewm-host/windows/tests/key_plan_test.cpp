// The Windows backend's choice of how to inject a character keysym (key_plan.h), on Linux.
#include "key_plan.h"

#include <gtest/gtest.h>

using remotewm::host::win::CharKeyPlan;
using remotewm::host::win::planCharKey;
using Kind = CharKeyPlan::Kind;

namespace {
// VkKeyScanExW results on the US layout: low byte the virtual key, high byte 1 = Shift, 6 = Ctrl+Alt (AltGr).
constexpr int kA = 0x41, kShiftA = 0x141, kPeriod = 0xBE, kShiftPeriod = 0x1BE, kShift1 = 0x131, kSpace = 0x20;
constexpr int kAltGrE = 0x645;  // e.g. '€' on a German layout: AltGr + E
}  // namespace

TEST(WinKeyPlan, CharactersOfTheLayoutAreTheirVirtualKeyWithTheShiftTheyNeed) {
    // 'a', '.', ' ': a plain press, held until its release.
    for (int scan : {kA, kPeriod, kSpace}) {
        const CharKeyPlan p = planCharKey(scan, false, scan == kA, false, false);
        EXPECT_EQ(p.kind, Kind::VirtualKey);
        EXPECT_EQ(p.vk, scan & 0xff);
        EXPECT_TRUE(p.plainPress());
    }
    // 'A', '>', '!' without the controller's Shift: a tap with Shift around it.
    for (int scan : {kShiftA, kShiftPeriod, kShift1}) {
        const CharKeyPlan p = planCharKey(scan, false, scan == kShiftA, false, false);
        EXPECT_EQ(p.kind, Kind::VirtualKey);
        EXPECT_EQ(p.vk, scan & 0xff);
        EXPECT_TRUE(p.shift);
        EXPECT_FALSE(p.plainPress());
    }
    // ... and with the controller's Shift held: a plain press.
    EXPECT_TRUE(planCharKey(kShiftPeriod, false, false, true, false).plainPress());
    // 'a' while the controller holds Shift: Shift is lifted around the key (the character decides).
    EXPECT_TRUE(planCharKey(kA, false, true, true, false).releaseHeldShift);
    // AltGr characters: Ctrl + right Alt around the key.
    EXPECT_TRUE(planCharKey(kAltGrE, false, false, false, false).altGr);
}

TEST(WinKeyPlan, CapsLockInvertsShiftForLettersOnly) {
    // 'a' with Caps Lock on needs Shift to come out lowercase.
    EXPECT_TRUE(planCharKey(kA, true, true, false, false).shift);
    // 'A' with Caps Lock on is the bare key.
    EXPECT_TRUE(planCharKey(kShiftA, true, true, false, false).plainPress());
    // Caps Lock does not affect '.'.
    EXPECT_TRUE(planCharKey(kPeriod, true, false, false, false).plainPress());
}

TEST(WinKeyPlan, ShortcutsUseTheRealKeyWithTheModifiersTheCharacterNeeds) {
    // Ctrl+Shift+A (keysym 'A', Shift held): the key, Shift already down.
    CharKeyPlan p = planCharKey(kShiftA, false, true, true, true);
    EXPECT_EQ(p.kind, Kind::VirtualKey);
    EXPECT_EQ(p.vk, 0x41);
    EXPECT_TRUE(p.plainPress());
    // Ctrl+'>' without Shift held: Shift is added around the key.
    p = planCharKey(kShiftPeriod, false, false, false, true);
    EXPECT_EQ(p.kind, Kind::VirtualKey);
    EXPECT_TRUE(p.shift);
    EXPECT_FALSE(p.plainPress());
    // Ctrl+'a' while Shift is held: Shift is lifted around the key.
    p = planCharKey(kA, false, true, true, true);
    EXPECT_TRUE(p.releaseHeldShift);
    // Ctrl + an AltGr character.
    EXPECT_TRUE(planCharKey(kAltGrE, false, false, false, true).altGr);
}

TEST(WinKeyPlan, CharactersTheLayoutCannotTypeAreUnicodeExceptInShortcuts) {
    for (int scan : {-1, 0xffff, 0x0bff, 0x0841 /* Hankaku bit */}) {
        EXPECT_EQ(planCharKey(scan, false, false, false, false).kind, Kind::Unicode) << std::hex << scan;
        EXPECT_EQ(planCharKey(scan, false, false, false, true).kind, Kind::Unsupported) << std::hex << scan;
    }
}

// Windows 11 Notepad finding: "AbC >x !Y" typed in a burst arrived as "AbC .x 1y" (Shift changed state before
// Notepad read the key in front of it). Bursts are paced; keys at typing speed are not delayed.
TEST(WinInputPacer, BurstsArePacedAndModifierChangesWaitForTheKeysBeforeThem) {
    using P = remotewm::host::win::InputPacer;
    P p;
    std::int64_t t = 1'000'000;
    auto inject = [&](bool modifier, bool down) {
        t += p.delayUs(modifier, down, t);
        p.injected(modifier, down, t);
        return t;
    };
    // Shift down, A down / up, Shift up, b down / up, Shift down, C down / up, Shift up - all at once.
    const std::int64_t shiftDown = inject(true, true);
    EXPECT_EQ(shiftDown, 1'000'000) << "the first event goes in at once";
    EXPECT_FALSE(p.modifierAfterKeys(true));
    const std::int64_t aDown = inject(false, true);
    EXPECT_GE(aDown - shiftDown, P::kKeyGapUs) << "a key waits a little after a modifier change";
    const std::int64_t aUp = inject(false, false);
    EXPECT_EQ(aUp, aDown) << "releases are not delayed";
    EXPECT_TRUE(p.modifierAfterKeys(true));
    const std::int64_t shiftUp = inject(true, false);
    EXPECT_GE(shiftUp - aUp, P::kModifierGapUs) << "Shift waits for the key before it";
    const std::int64_t bDown = inject(false, true);
    EXPECT_GE(bDown - shiftUp, P::kKeyGapUs);
    inject(false, false);
    const std::int64_t shiftDown2 = inject(true, true);
    EXPECT_GE(shiftDown2 - bDown, P::kModifierGapUs);
    // Plain keys in a burst: at most one press per kKeyGapUs.
    const std::int64_t x = inject(false, true);
    inject(false, false);
    const std::int64_t y = inject(false, true);
    EXPECT_EQ(y - x, P::kKeyGapUs);
}

TEST(WinInputPacer, TypingSpeedIsNeverDelayed) {
    remotewm::host::win::InputPacer p;
    std::int64_t t = 0;
    for (int i = 0; i < 20; ++i) {
        const bool modifier = i % 4 == 0 || i % 4 == 3;  // Shift down, key down, key up, Shift up
        t += 60'000;                                      // 60 ms apart: a fast typist
        EXPECT_EQ(p.delayUs(modifier, i % 4 < 2, t), 0) << i;
        p.injected(modifier, i % 4 < 2, t);
    }
}
