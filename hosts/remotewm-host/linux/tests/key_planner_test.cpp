// KeyPlanner / KeyInjector against real XKB layouts compiled by xkbcommon (xkb-data in the dev image).
#include "remotewm/kwin/key_planner.h"

#include <gtest/gtest.h>

using namespace remotewm;
using namespace remotewm::kwin;
using seamless::KeyInput;

namespace {
constexpr std::uint32_t kA = 30, kB = 48, k1 = 2, k2 = 3, k7 = 8, kQ = 16, kE = 18, kDot = 52, kTab = 15, kSlash = 53,
                        kReturn = 28, kC = 46, kMinus = 12;
KeyAction down(std::uint32_t c) {
    return {KeyAction::Kind::Key, c, true};
}
KeyAction up(std::uint32_t c) {
    return {KeyAction::Kind::Key, c, false};
}

class Planner : public ::testing::Test {
protected:
    void load(const char* layout, const char* variant = "") {
        ASSERT_TRUE(planner.setKeymapNames(layout, variant)) << "xkb layout " << layout << " missing (xkb-data)";
    }
    std::vector<KeyAction> type(std::uint32_t keysym, std::uint32_t mods = 0, std::uint32_t code = 0) {
        std::vector<KeyAction> out;
        EXPECT_EQ(inj.key(KeyInput(keysym, true, mods, code), true, out), "");
        EXPECT_EQ(inj.key(KeyInput(keysym, false, mods, code), true, out), "");
        return out;
    }
    KeyPlanner planner;
    KeyInjector inj{planner};
};
}  // namespace

TEST_F(Planner, UsLettersDigitsAndShiftedPunctuation) {
    load("us");
    auto a = planner.lookup('a');
    ASSERT_TRUE(a);
    EXPECT_EQ(a->code, kA);
    EXPECT_FALSE(a->shift);
    auto A = planner.lookup('A');
    ASSERT_TRUE(A);
    EXPECT_EQ(A->code, kA);
    EXPECT_TRUE(A->shift);
    auto gt = planner.lookup('>');
    ASSERT_TRUE(gt);
    EXPECT_EQ(gt->code, kDot);
    EXPECT_TRUE(gt->shift);
    auto bang = planner.lookup('!');
    ASSERT_TRUE(bang);
    EXPECT_EQ(bang->code, k1);
    EXPECT_TRUE(bang->shift);
    EXPECT_FALSE(planner.lookup(0x6c1));  // Cyrillic_a is not on US
}

TEST_F(Planner, ShiftIsTappedAroundTheKeyDownOnly) {
    load("us");
    EXPECT_EQ(type('A'), (std::vector<KeyAction>{down(kEvLeftShift), down(kA), up(kEvLeftShift), up(kA)}));
    EXPECT_EQ(type('a'), (std::vector<KeyAction>{down(kA), up(kA)}));
    EXPECT_FALSE(inj.anyHeld());
}

TEST_F(Planner, GermanLayoutUsesAltGrAndItsOwnShiftLevels) {
    load("de", "nodeadkeys");
    auto at = planner.lookup('@');  // AltGr+Q
    ASSERT_TRUE(at);
    EXPECT_EQ(at->code, kQ);
    EXPECT_TRUE(at->level3);
    EXPECT_FALSE(at->shift);
    auto slash = planner.lookup('/');  // Shift+7
    ASSERT_TRUE(slash);
    EXPECT_EQ(slash->code, k7);
    EXPECT_TRUE(slash->shift);
    auto euro = planner.lookup(0x20ac);  // AltGr+E
    ASSERT_TRUE(euro);
    EXPECT_EQ(euro->code, kE);
    EXPECT_TRUE(euro->level3);
    EXPECT_EQ(type('@'), (std::vector<KeyAction>{down(kEvRightAlt), down(kQ), up(kEvRightAlt), up(kQ)}));
}

TEST_F(Planner, HeldShiftIsLiftedForACharacterThatDoesNotWantIt) {
    load("us");
    std::vector<KeyAction> out;
    ASSERT_EQ(inj.key(KeyInput(0xffe1, true, seamless::kModShift, 50), true, out), "");  // Shift_L held
    EXPECT_EQ(out, (std::vector<KeyAction>{down(kEvLeftShift)}));
    out.clear();
    // The controller's layout produced '/' with Shift held (e.g. German Shift+7): US '/' is unshifted.
    ASSERT_EQ(inj.key(KeyInput('/', true, seamless::kModShift, 61), true, out), "");
    EXPECT_EQ(out, (std::vector<KeyAction>{up(kEvLeftShift), down(kSlash), down(kEvLeftShift)}));
    out.clear();
    ASSERT_EQ(inj.key(KeyInput('/', false, seamless::kModShift, 61), true, out), "");
    EXPECT_EQ(out, (std::vector<KeyAction>{up(kSlash)}));
    out.clear();
    ASSERT_EQ(inj.key(KeyInput('A', true, seamless::kModShift, 38), true, out), "");  // wants Shift: already held
    EXPECT_EQ(out, (std::vector<KeyAction>{down(kA)}));
    out.clear();
    inj.releaseAll(out);
    EXPECT_EQ(out, (std::vector<KeyAction>{up(kA), up(kEvLeftShift)}));  // ordinary keys first, modifiers last
}

TEST_F(Planner, ControlFromModifiersAndShiftForNonCharacterKeys) {
    load("us");
    EXPECT_EQ(type('c', seamless::kModControl),
              (std::vector<KeyAction>{down(kEvLeftCtrl), down(kC), up(kEvLeftCtrl), up(kC)}));
    EXPECT_EQ(type(0xff09, seamless::kModShift),  // Shift+Tab
              (std::vector<KeyAction>{down(kEvLeftShift), down(kTab), up(kEvLeftShift), up(kTab)}));
    EXPECT_EQ(type(0xff0d), (std::vector<KeyAction>{down(kReturn), up(kReturn)}));
    // A character ignores a stale Shift bit: '-' stays '-' (not '_').
    EXPECT_EQ(type('-', seamless::kModShift), (std::vector<KeyAction>{down(kMinus), up(kMinus)}));
}

TEST_F(Planner, KeyUpPairsByPhysicalCodeEvenWhenTheKeysymChanged) {
    load("us");
    std::vector<KeyAction> out;
    ASSERT_EQ(inj.key(KeyInput('b', true, 0, 56), true, out), "");
    out.clear();
    ASSERT_EQ(inj.key(KeyInput('B', false, 0, 56), true, out), "");  // Shift pressed while 'b' was down
    EXPECT_EQ(out, (std::vector<KeyAction>{up(kB)}));
    EXPECT_FALSE(inj.anyHeld());
}

TEST_F(Planner, UnknownKeysymsFallBackToKWinsKeysymLookupOrAreRefused) {
    load("us");
    std::vector<KeyAction> out;
    ASSERT_EQ(inj.key(KeyInput(0x6c1, true), true, out), "");
    EXPECT_EQ(out, (std::vector<KeyAction>{{KeyAction::Kind::Keysym, 0x6c1, true}}));
    out.clear();
    ASSERT_EQ(inj.key(KeyInput(0x6c1, false), true, out), "");
    EXPECT_EQ(out, (std::vector<KeyAction>{{KeyAction::Kind::Keysym, 0x6c1, false}}));
    out.clear();
    EXPECT_EQ(inj.key(KeyInput(0x6c1, true), false, out), "unmapped");
    EXPECT_TRUE(out.empty());
}

TEST_F(Planner, AKeymapStringFromTheSeatCompiles) {
    load("us");
    KeyPlanner p2;
    EXPECT_FALSE(p2.setKeymap("garbage"));
    EXPECT_FALSE(p2.valid());
    EXPECT_EQ(p2.lookup('a'), std::nullopt);
}
