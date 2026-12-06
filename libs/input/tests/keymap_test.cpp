#include "remotewm/input/keymap.h"

#include <gtest/gtest.h>

#include <set>

using namespace remotewm::input;

TEST(Keymap, TableIsConsistent) {
    std::set<Usage> usages;
    for (const auto& k : keyTable()) {
        EXPECT_TRUE(usages.insert(k.usage).second) << k.name;
        EXPECT_NE(k.evdev, 0) << k.name;
        EXPECT_NE(k.rdpScancode, 0) << k.name;
        if (k.flags & KeyPrintable) {
            EXPECT_EQ(k.keysym, 0u) << k.name;
            EXPECT_NE(k.base, 0) << k.name;
        } else {
            EXPECT_NE(k.keysym, 0u) << k.name;
        }
    }
    EXPECT_GE(keyTable().size(), 130u);  // 105-key layout + F13-24 + JIS/KS + media
}

TEST(Keymap, EvdevRoundTripAndQtScancode) {
    for (const auto& k : keyTable()) {
        const Usage canonical = evdevToUsage(k.evdev);
        ASSERT_NE(canonical, kNoUsage) << k.name;
        EXPECT_EQ(*usageToEvdev(canonical), k.evdev) << k.name;
        EXPECT_EQ(*usageToXkbKeycode(k.usage), k.evdev + 8u);
        EXPECT_EQ(qtNativeScancodeLinuxToUsage(k.evdev + 8u), canonical);
    }
    EXPECT_EQ(evdevToUsage(0), kNoUsage);
    EXPECT_EQ(xkbKeycodeToUsage(3), kNoUsage);
    EXPECT_EQ(qtNativeScancodeLinuxToUsage(38), key::A);  // xkb keycode 38 = 'a' position
    EXPECT_EQ(qtNativeScancodeLinuxToUsage(36), key::Enter);
    EXPECT_EQ(qtNativeScancodeLinuxToUsage(133), key::LeftGui);
    EXPECT_EQ(qtNativeScancodeLinuxToUsage(113), key::Left);
    EXPECT_EQ(qtNativeScancodeLinuxToUsage(94), key::NonUsBackslash);
}

TEST(Keymap, RdpScancodeSpotChecks) {
    EXPECT_EQ(*usageToRdpScancode(key::A), (RdpScancode{0x1E, false, false}));
    EXPECT_EQ(*usageToRdpScancode(key::Escape), (RdpScancode{0x01, false, false}));
    EXPECT_EQ(*usageToRdpScancode(key::Enter), (RdpScancode{0x1C, false, false}));
    EXPECT_EQ(*usageToRdpScancode(key::KpEnter), (RdpScancode{0x1C, true, false}));
    EXPECT_EQ(*usageToRdpScancode(key::LeftCtrl), (RdpScancode{0x1D, false, false}));
    EXPECT_EQ(*usageToRdpScancode(key::RightCtrl), (RdpScancode{0x1D, true, false}));
    EXPECT_EQ(*usageToRdpScancode(key::RightAlt), (RdpScancode{0x38, true, false}));
    EXPECT_EQ(*usageToRdpScancode(key::LeftGui), (RdpScancode{0x5B, true, false}));
    EXPECT_EQ(*usageToRdpScancode(key::Delete), (RdpScancode{0x53, true, false}));
    EXPECT_EQ(*usageToRdpScancode(key::KpDecimal), (RdpScancode{0x53, false, false}));
    EXPECT_EQ(*usageToRdpScancode(key::Up), (RdpScancode{0x48, true, false}));
    EXPECT_EQ(*usageToRdpScancode(key::F11), (RdpScancode{0x57, false, false}));
    EXPECT_EQ(*usageToRdpScancode(key::PrintScreen), (RdpScancode{0x37, true, false}));
    EXPECT_EQ(*usageToRdpScancode(key::Pause), (RdpScancode{0x45, false, true}));
    EXPECT_EQ(*usageToRdpScancode(key::NumLock), (RdpScancode{0x45, false, false}));
    EXPECT_EQ(*usageToRdpScancode(key::NonUsBackslash), (RdpScancode{0x56, false, false}));
    EXPECT_FALSE(usageToRdpScancode(hidKey(0x03)).has_value());
    EXPECT_EQ(rdpScancodeToUsage(0x1D, true), key::RightCtrl);
    EXPECT_EQ(rdpScancodeToUsage(0x45, false), key::NumLock);
    EXPECT_EQ(rdpScancodeToUsage(0x47, true), key::Home);
    EXPECT_EQ(rdpScancodeToUsage(0, false), kNoUsage);
    // (code, extended) pairs are unique except documented aliases.
    std::set<std::pair<int, bool>> seen;
    for (const auto& k : keyTable()) {
        if (k.flags & KeyExtended1)
            continue;
        if (k.usage == key::NonUsHash || k.usage == key::ConsumerMute || k.usage == key::ConsumerVolUp ||
            k.usage == key::ConsumerVolDown)
            continue;
        EXPECT_TRUE(seen.insert({k.rdpScancode, (k.flags & KeyExtended) != 0}).second) << k.name;
    }
}

TEST(Keymap, KeysymSpotChecks) {
    EXPECT_EQ(usageToKeysym(key::Enter), 0xFF0Du);
    EXPECT_EQ(usageToKeysym(key::Backspace), 0xFF08u);
    EXPECT_EQ(usageToKeysym(key::Tab), 0xFF09u);
    EXPECT_EQ(usageToKeysym(key::Escape), 0xFF1Bu);
    EXPECT_EQ(usageToKeysym(key::Delete), 0xFFFFu);
    EXPECT_EQ(usageToKeysym(key::Home), 0xFF50u);
    EXPECT_EQ(usageToKeysym(key::Left), 0xFF51u);
    EXPECT_EQ(usageToKeysym(key::Up), 0xFF52u);
    EXPECT_EQ(usageToKeysym(key::Right), 0xFF53u);
    EXPECT_EQ(usageToKeysym(key::Down), 0xFF54u);
    EXPECT_EQ(usageToKeysym(key::PageUp), 0xFF55u);
    EXPECT_EQ(usageToKeysym(key::PageDown), 0xFF56u);
    EXPECT_EQ(usageToKeysym(key::End), 0xFF57u);
    EXPECT_EQ(usageToKeysym(key::Insert), 0xFF63u);
    EXPECT_EQ(usageToKeysym(key::F1), 0xFFBEu);
    EXPECT_EQ(usageToKeysym(key::F12), 0xFFC9u);
    EXPECT_EQ(usageToKeysym(key::LeftShift), 0xFFE1u);
    EXPECT_EQ(usageToKeysym(key::RightShift), 0xFFE2u);
    EXPECT_EQ(usageToKeysym(key::LeftCtrl), 0xFFE3u);
    EXPECT_EQ(usageToKeysym(key::RightCtrl), 0xFFE4u);
    EXPECT_EQ(usageToKeysym(key::LeftAlt), 0xFFE9u);
    EXPECT_EQ(usageToKeysym(key::RightAlt), 0xFFEAu);
    EXPECT_EQ(usageToKeysym(key::LeftGui), 0xFFEBu);
    EXPECT_EQ(usageToKeysym(key::Kp0), 0xFFB0u);
    EXPECT_EQ(usageToKeysym(key::KpEnter), 0xFF8Du);
    EXPECT_EQ(usageToKeysym(key::A), 0u);
    EXPECT_EQ(keysymToUsage(0xFF1B), key::Escape);
    EXPECT_EQ(unicodeToKeysym(U'a'), 0x61u);
    EXPECT_EQ(unicodeToKeysym(U'ß'), 0xDFu);
    EXPECT_EQ(unicodeToKeysym(U'€'), 0x010020ACu);
    EXPECT_EQ(unicodeToKeysym(U'あ'), 0x01003042u);
    EXPECT_EQ(unicodeToKeysym(0x1F600), 0x0101F600u);
    EXPECT_EQ(unicodeToKeysym(0xD800), 0u);
    EXPECT_EQ(unicodeToKeysym(0x110000), 0u);
    EXPECT_EQ(unicodeToKeysym(0x03), 0u);
    EXPECT_EQ(unicodeToKeysym(U'\r'), 0xFF0Du);
    EXPECT_EQ(combiningMarkToDeadKeysym(0x0301), 0xFE51u);
    EXPECT_EQ(usLayoutChar(key::Digit2, true), U'@');
    EXPECT_EQ(usLayoutChar(key::Enter, false), 0u);
}
